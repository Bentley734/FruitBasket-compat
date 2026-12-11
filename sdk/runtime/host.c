// host.c - phoned: the GTA VI (PPSA38500) phone app host. The resident payload that puts custom apps into the phone.
// Send it once (before the game loads the phone: at boot or before starting the game); it stays resident and follows
// game restarts. Apps are separate payloads (client.c + the app's app.c) that register with the host over UDP
// (proto.h) at any time: they appear on the home grid at the next phone open and disappear when they stop.
//
//  * load hook 0x209de30 (LOAD cave): the phone launcher, home screen and app tile are edited as the game loads them
//    (once per session): the cave finds each by a name it holds and hands the original to the host, which runs the
//    file's edit program on it (edit.c; files.h from phonekit/framework.py: none of the game's bytes are in this
//    payload); the game's unused dev-app screen (app_sandbox_main, loaded on every app open) is swapped for the focused app's screen.
//  * event hook 0x33ae110 (EV cave): CELLPHONE events -> grid focus (which app is active) and app button events.
//  * walker hook 0x25ca33c (WK cave): learns the hint-widget class (our models' class) and the home screen's app list.
//  * notify hook 0x71604f0 (NT cave, script thread): allocates + registers the two models PhoneApp / PhoneAppUI,
//    writes ints and RawTexts the game's way; calls the G cave, which appends the apps to the home grid's list.
// Control block CTL (free bss) is shared with the caves: see docs/internals.md.
// Triggers in /data/fruitbasket/phoned: stop (remove the hooks + exit), killgame (end the game: test restarts).
// The FruitBasket app (the store) is built into phoned: at start phoned installs it when it is missing, older than
// the built-in copy, or damaged (its app.elf doesn't match the SHA-256 in its app.json or of the built-in copy).
// Installed apps (/data/fruitbasket/apps/<slug>/app.elf): started through the ELF loader (127.0.0.1:9021) when phoned
// starts and again when one dies (no heartbeat), up to LAUNCH_TRIES times. Not: apps that stopped themselves (stop
// trigger) and apps with a file named "disabled" in their folder.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <stdarg.h>
#include <stddef.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <sys/time.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <dirent.h>
#include <ps5/kernel.h>
#include "copy_bounds.h"
#include "proto.h"
#include "files.h"           // framework edit programs (launcher, home, tile) + the needles the load cave finds files by
#include "caves.h"
#include "store.h"           // the FruitBasket app (STORE_ELF, STORE_JSON): phoned installs / repairs it
#include "sha256.h"
#include "fbutil.h"
#include "digamma_controls.h"
#include "video_timing.h"

#define TITLE "PPSA38500"
#define ROOT  FB_ROOT
#define PDIR   ROOT "/phoned"
#define OWNER PDIR "/owner"            // single instance: the newest host wins
#ifndef FB_COMPAT_PHONE_ICONS
#define FB_COMPAT_PHONE_ICONS 0
#endif
#define HOST_ID 0x50484f4eu           // 'PHON': CTL APPID of the host's models
#define MODEL0 "PhoneApp"
#define MODEL1 "PhoneAppUI"
#define MODEL2 "PhoneCard"             // the home-screen card's models
#define MODEL3 "PhoneCardUI"
#define MENT  (CTL + 0x3d0)   // 2 x u64 handle entries of models 2, 3
#define MSLOT (CTL + 0x3e0)   // 3 x {u32 handle, u32 owner} (ASEL 4, 5, 6)
#define MODEL4 "PhoneNav"              // the active app's page (single-screen apps: panels bound to it)
#define MENT4 (CTL + 0x3f8)   // u64 handle entry of model 4
#define LOAD_MAX 0x3c0                // the load cave's room (the event cave is 0x400 after it)
#define APPAREA (4u << 20)            // buffer room for app screens (append-only: a screen the game parsed is never overwritten)
_Static_assert(NFILES == 3, "framework files: launcher, home, tile");

// ---- eboot sites / caves ----
#define SITE  0x209de30ull   // load
#define CAVE  0x936ac40ull
#define ESITE 0x33ae110ull   // event
#define ECAVE 0x936b040ull
#define WSITE 0x25ca33cull   // walker
#define WCAVE 0x936b200ull
#define NSITE 0x71604f0ull   // notify (script thread)
#define NCAVE 0x9369b00ull
#define GCAVE 0x936a600ull   // grid (called from NCAVE)
static const uint8_t ORIG[8]  = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56};
static const uint8_t EORIG[8] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56};
static const uint8_t WORIG[8] = {0xc6, 0x85, 0x5b, 0xfd, 0xff, 0xff, 0x01, 0xc7};
static const uint8_t NORIG[8] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56};

// ---- control block (see docs/internals.md) ----
#define CTL   0xE7C2000ull
#define CTL_N 0x1080
#define READY (CTL + 0x00)
#define CALLS (CTL + 0x04)
#define BUF   (CTL + 0x08)
#define ALLOC (CTL + 0x10)
#define CLAIM (CTL + 0x14)
#define NTAB  (CTL + 0x18)
#define WAITS (CTL + 0x1c)
#define TAB   (CTL + 0x40)    // 4 x 0x40 file entries
#define LIDX  (CTL + 0x540)   // load cave: loads recorded; LRING 8 x 0x20 {u32 size, 0, head[16], tail[8]} (diagnostics)
#define LRING (CTL + 0x550)
#define TXT   (CTL + 0x140)   // 4 x 0x80 UTF-8 text buffers
#define TREQ  (CTL + 0x500)
#define WCNT  (CTL + 0x510)
#define WIDX  (CTL + 0x518)
#define TDST  (CTL + 0x520)   // 4 x u32 object << 16 | offset
#define GREQ  (CTL + 0x700)
#define GCNT  (CTL + 0x704)
#define GOBJ  (CTL + 0x708)
#define GLTY  (CTL + 0x720)
#define GENT3 (CTL + 0x728)
#define GENT4 (CTL + 0x730)
#define GITY  (CTL + 0x738)
#define GLAST (CTL + 0x748)
#define GDIAG (CTL + 0x74c)
#define HSLOT3 (CTL + 0x750)  // +8: HSLOT4
#define APPID (CTL + 0x760)   // u32 owner of the registered models (HOST_ID)
#define GTAB  (CTL + 0x340)   // 8 x {item handle entry, box handle entry} (G cave)
#define GN    (CTL + 0x3c0)
#define GROWN (CTL + 0x3c4)
#define GGEN  (CTL + 0x3c8)   // u32: GTAB / GN changed (the G cave applies it to an open phone's list too)
#define EIDX  (CTL + 0x800)
#define EENT  (CTL + 0x840)   // 64 x 16 event ring
#define WENT  (CTL + 0xc40)   // 16 x 32 walker ring
#define AREQ  (CTL + 0xf80)
#define ATYPE (CTL + 0xf88)
#define ANAME (CTL + 0xf90)
#define AOBJ  (CTL + 0xf98)
#define AHEAP (CTL + 0xfa0)
#define AZERO (CTL + 0xfa8)
#define AHIDX (CTL + 0xfac)
#define AINIT (CTL + 0xfb0)
#define WREQ  (CTL + 0xfd0)
#define AENT  (CTL + 0xfd8)
#define WLIST (CTL + 0xfe0)
#define TCOPY (CTL + 0x1000)
#define ASEL  (CTL + 0x1058)
#define WSEL  (CTL + 0x105c)
#define AENT2 (CTL + 0x1060)
#define CELLPHONE 0xc44a10d7u
#define EV_FOCUS  0x984750e7u  // CELLPHONE {app id, index}: an app on the home grid got focus
#define HINT_HDR_RAW 0x2e28dfdcu   // _widgetHeaderRawText / _widgetSubheaderRawText: walker hits that show the
#define HINT_SUB_RAW 0xb0eb3848u   // hint-widget class (the class our models are made of)
#define APP_LIST  0x5bb4c195u  // UiHomeScreenApp._homeScreenDynamicAppList
#define HEAP_LO 0xf000000000ull
#define HEAP_HI 0xf100000000ull
static int heap(uint64_t p) { return p >= HEAP_LO && p < HEAP_HI; }

int sceKernelGetAppInfo(int pid, void *info);
static FILE *g_f;
static double phone_now(void) { struct timeval tv; gettimeofday(&tv, NULL); return tv.tv_sec + tv.tv_usec / 1e6; }
static double video_now(void) {
    struct timespec ts;
    if (!clock_gettime(CLOCK_MONOTONIC, &ts)) return ts.tv_sec + ts.tv_nsec / 1e9;
    return phone_now();
}
static void phone_log(const char *fmt, ...) {
    if (!g_f) return; time_t t = time(NULL); struct tm tm; localtime_r(&t, &tm);
    fprintf(g_f, "%02d:%02d:%02d ", tm.tm_hour, tm.tm_min, tm.tm_sec);
    va_list a; va_start(a, fmt); vfprintf(g_f, fmt, a); va_end(a); fputc('\n', g_f); fflush(g_f);
}
#define L phone_log
static int phone_trigger(const char *name) {
    char p[256]; struct stat st; snprintf(p, sizeof p, "%s/%s", PDIR, name);
    if (stat(p, &st)) return 0; unlink(p); return 1;
}

// ---- the game process and its memory ----
static int title_of_pid(pid_t pid, char out[16]) {
    uint8_t info[0x100]; memset(info, 0, sizeof info);
    if (sceKernelGetAppInfo(pid, info)) return -1;
    for (size_t i = 0; i + 9 <= sizeof info; i++) {
        size_t k;
        for (k = 0; k < 9; k++) { uint8_t c = info[i + k]; if (k < 4 ? (c < 'A' || c > 'Z') : (c < '0' || c > '9')) break; }
        if (k == 9) { memcpy(out, info + i, 9); out[9] = 0; return 0; }
    }
    return -1;
}
static pid_t find_gta(void) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t sz = 0; uint8_t *buf, *p; pid_t found = -1; char tid[16];
    if (sysctl(mib, 4, NULL, &sz, NULL, 0) || !(buf = malloc(sz))) return -1;
    if (sysctl(mib, 4, buf, &sz, NULL, 0)) { free(buf); return -1; }
    for (p = buf; p < buf + sz;) {
        struct kinfo_proc *ki = (struct kinfo_proc *)p;
        if (ki->ki_structsize <= 0) break;
        p += ki->ki_structsize;
        if (ki->ki_pid <= 0 || strncmp(ki->ki_comm, "eboot.bin", 9)) continue;
        if (!title_of_pid(ki->ki_pid, tid) && !strcmp(tid, TITLE)) { found = ki->ki_pid; break; }
    }
    free(buf); return found;
}
// code (read-only pages too): through the game's page tables
static pid_t g_pid = -1; static uint64_t g_dmap, g_cr3;
static uint64_t proc_cr3(pid_t pid) {
    intptr_t proc = kernel_get_proc(pid); if (!proc || !KERNEL_OFFSET_VMSPACE_VM_PMAP) return 0;
    uint64_t vms = (uint64_t)kernel_getlong(proc + KERNEL_OFFSET_PROC_P_VMSPACE), d[2];
    if (!vms || kernel_copyout((intptr_t)(vms + KERNEL_OFFSET_VMSPACE_VM_PMAP + 32), d, sizeof d)) return 0;
    g_dmap = d[0] - d[1]; return d[1];
}
static uint64_t v2p(uint64_t va, uint64_t *lim) {
    uint64_t e = g_cr3 & 0x000ffffffffff000ull;
    for (int sh = 39; sh >= 12; sh -= 9) {
        e = (uint64_t)kernel_getlong((intptr_t)(g_dmap + e + ((va >> sh) & 0x1ff) * 8));
        if (!(e & 1)) return (uint64_t)-1;
        if ((e & 0x80) || sh == 12) {
            e &= (1ull << 52) - (1ull << sh); e |= va & ((1ull << sh) - 1);
            if (lim) *lim = (e | ((1ull << sh) - 1)) + 1; return e;
        }
        e &= 0x000ffffffffff000ull;
    }
    return (uint64_t)-1;
}
static int prw(uint64_t va, void *buf, size_t len, int w) {
    uintptr_t local = (uintptr_t)buf;
    if (!fb_copy_range_ok(va, local, len)) return -1;
    while (len) {
        uint64_t lim = 0, pa = v2p(va, &lim); if (pa == (uint64_t)-1) return -1;
        if (lim <= pa || pa > UINT64_MAX - g_dmap) return -1;
        uint64_t target = g_dmap + pa;
        size_t c = len;
        if ((uint64_t)c > lim - pa) c = (size_t)(lim - pa);
        c = fb_copy_piece(va, local, c);
        c = fb_copy_piece(target, local, c);
        if (!fb_copy_range_ok(target, local, c)) return -1;
        if (w ? kernel_copyin((void *)local, (intptr_t)target, c) : kernel_copyout((intptr_t)target, (void *)local, c)) return -1;
        len -= c;
        if (len) { va += c; local += c; }
    }
    return 0;
}
// data (bss/heap): through the process first, which also pages in memory the game has not touched yet
static int data_piece(uint64_t a, void *b, size_t n, void *context) {
    int w = *(const int *)context;
    int result = w ? kernel_proc_copyin(g_pid, b, (intptr_t)a, n) : kernel_proc_copyout(g_pid, (intptr_t)a, b, n);
    // Keep the existing fallback, limited to this one piece. A failed piece
    // never causes the complete logical transfer to be replayed.
    return result ? prw(a, b, n, w) : 0;
}
static int dw(uint64_t a, const void *b, size_t n) { int w = 1; return fb_copy_bounded(a, (void *)b, n, data_piece, &w); }
static int dr(uint64_t a, void *b, size_t n) { int w = 0; return fb_copy_bounded(a, b, n, data_piece, &w); }
static uint32_t rdw(uint64_t a) { uint32_t v = 0; dr(a, &v, 4); return v; }
static uint64_t rq(uint64_t a) { uint64_t v = 0; dr(a, &v, 8); return v; }
static int w32(uint64_t a, uint32_t v) { return dw(a, &v, 4); }
static int w64(uint64_t a, uint64_t v) { return dw(a, &v, 8); }
static int allz(const uint8_t *b, size_t n) { for (size_t i = 0; i < n; i++) if (b[i]) return 0; return 1; }
static int hexb(const char *h, uint8_t *o, int max) {   // -1 if the code does not fit (never install a truncated cave)
    int n = 0; for (; h[0] && h[1]; h += 2) { if (n >= max) return -1; unsigned v; sscanf(h, "%2x", &v); o[n++] = (uint8_t)v; } return n; }
static uint32_t joaat(const char *s) { uint32_t h = 0; for (; *s; s++) { uint8_t c = (uint8_t)*s; if (c >= 'A' && c <= 'Z') c += 32; h += c; h += h << 10; h ^= h >> 6; } h += h << 3; h ^= h >> 11; h += h << 15; return h; }
static uint32_t joaat_cs(const char *s) { uint32_t h = 0; for (; *s; s++) { h += (uint8_t)*s; h += h << 10; h ^= h >> 6; } h += h << 3; h ^= h >> 11; h += h << 15; return h; }
static void jmp_at(uint8_t j[8], const uint8_t orig[8], uint64_t site, uint64_t cave, int nops) {   // jmp cave + nop padding
    memcpy(j, orig, 8); int32_t r = (int32_t)(cave - (site + 5)); j[0] = 0xe9; memcpy(j + 1, &r, 4); memset(j + 5, 0x90, nops);
}

// ---- hooks: walker + notify (installed after the load/event hooks) ----
static void install_wk(void) {
    uint8_t s[8], j[8], c[0xc0], cur[0x80]; int n = hexb(WK_HEX, c, sizeof c); jmp_at(j, WORIG, WSITE, WCAVE, 2);
    if (n < 0) { L("walker cave too big"); return; }
    if (prw(WSITE, s, 8, 0)) { L("walker site unreadable"); return; }
    if (!memcmp(s, j, 8)) { L("walker hook present"); return; }
    if (memcmp(s, WORIG, 8)) { L("walker site not original"); return; }
    if (prw(WCAVE, cur, sizeof cur, 0) || !(allz(cur, sizeof cur) || !memcmp(cur, c, 11))) { L("walker cave area not free"); return; }
    if (prw(WCAVE, c, n, 1) || prw(WSITE, j, 8, 1)) { L("walker hook write failed"); return; }
    L("walker hook in");
}
static int g_nt;   // notify + grid caves are this build's: models and grid entry available
static void install_nt(void) {
    uint8_t s[8], j[8], c[0x770], cur[0x770], gc[0x640], gcur[0x640];
    int n = hexb(NT_HEX, c, sizeof c), gn = hexb(G_HEX, gc, sizeof gc); jmp_at(j, NORIG, NSITE, NCAVE, 1); g_nt = 0;
    if (n < 0 || gn < 0) { L("notify/grid cave too big for its area"); return; }
    if (prw(NSITE, s, 8, 0)) { L("notify site unreadable"); return; }
    if (!memcmp(s, j, 8)) {        // adopted: only if the code in the game is exactly this build's (never patch live code)
        if (prw(NCAVE, cur, n, 0) || memcmp(cur, c, n) || prw(GCAVE, gcur, gn, 0) || memcmp(gcur, gc, gn)) {
            L("notify hook present with other code: app models off until the game restarts (or send 'stop' first)"); return; }
        g_nt = 1; L("notify hook present (same code)"); return; }
    if (memcmp(s, NORIG, 8)) { L("notify site not original: no models"); return; }
    // free, or an earlier build of our caves (unreferenced: the site is original)
    if (prw(NCAVE, cur, n, 0) || !(allz(cur, n) || !memcmp(cur, "\x50\x51\x48\x8b\x07", 5) || !memcmp(cur, "\x83\x3c\x25", 3))) { L("notify cave area not free"); return; }
    if (prw(GCAVE, gcur, gn, 0) || !(allz(gcur, gn) || !memcmp(gcur, "\x48\x83\xec\x08", 4))) { L("grid cave area not free"); return; }
    if (w32(GREQ, 0)) return;                                       // grid entry off until the runtime arms it
    if (prw(GCAVE, gc, gn, 1) || prw(NCAVE, c, n, 1) || prw(NSITE, j, 8, 1)) { L("notify hook write failed"); return; }
    g_nt = 1; L("notify hook in");
}
static void unhook(uint64_t site, const uint8_t orig[8], uint64_t cave, int nops) {
    uint8_t s[8], j[8]; jmp_at(j, orig, site, cave, nops); if (!prw(site, s, 8, 0) && !memcmp(s, j, 8)) prw(site, (void *)orig, 8, 1);
}

// ---- the app registry ----
struct app {
    int used, ready;                       // ready: the whole screen file arrived
    char slug[24], name[48]; uint32_t token; struct sockaddr_in addr; double heard;
    uint8_t glyph, nev, card, card_art, card_hotkey, card_off; uint32_t ev[PH_MAXEV], id;
    uint32_t ssize, sgot; uint8_t *screen, *got;   // screen files (pages, concatenated) + which chunks arrived
    int npages, tabs, single; uint32_t poff[PH_MAXPAGES], psz[PH_MAXPAGES];
    uint64_t soff; uint64_t sbuf;          // where its screen is in the game's buffer (sbuf = that buffer)
    int32_t iv[PH_INTS]; char tv[PH_TEXTS][PH_TEXTLEN];
    uint32_t build; int stale;             // build: proto.h; stale: shows the build the game saw first this session
    uint8_t *own; uint32_t osize; int onp; uint32_t opoff[PH_MAXPAGES], opsz[PH_MAXPAGES];   // (stale: its own screen, back for the next game)
    uint64_t want[PH_MAXPICS]; int nwant; double tfree;   // the pictures it registered with (some refused while another app held their texture)
    int npics, smooth_video, deadline_video;
    struct pic {
        uint64_t key; uint32_t size, ngot, frames_received, frames_replaced, frames_incomplete; uint16_t w, h;
        uint8_t fmt, done, gen, clash, frame_pending, showing_frame;
        uint8_t *data, *got, *orig, *stage, *painted, *icon;
        uint64_t tex, mem;
    } pic[PH_MAXPICS];
};
static struct app A[PH_MAXAPPS];
static int g_sock = -1, g_active = -1, g_focus, g_gdirty = 1, g_card = -1;   // g_focus: 0, 1 custom app focused, 2 card app active
static int g_vpage, g_vtab;           // the active single-screen app's page, its last tab
static uint64_t g_abump;                   // next free byte of the app area (offset from BUF)

// ---- load + event hooks, file swap ----
#define NTABMAX 4
// a load-cave entry (load.asm): the file it serves holds the needle (at BUF + needle); the cave swaps in the file at
// BUF + off (an app screen: as written), or, for edit entries (the framework files), the one the host makes from the
// original the game is loading (edit_poll). BUF: the framework files (EDIT_CAP each), the needles, then the app area.
#define NEEDLES (NFILES * (uint64_t)EDIT_CAP)
#define NEEDLE_MAX 0x40
#define NEEDLE_SB (NEEDLES + NEEDLE_MAX * NFILES)
#define NEEDLE_PAGE(i) (NEEDLE_SB + NEEDLE_MAX * (uint64_t)(i))
#define TOTAL (NEEDLE_PAGE(NPAGES))
static void tab_entry(uint8_t *e, const char *needle, uint32_t ns, uint64_t off, uint64_t needle_off, uint32_t edit) {
    uint32_t nl = needle ? (uint32_t)strlen(needle) + 1 : 0;   // with its NUL: the whole string, not a prefix of a longer one
    memset(e, 0, 0x40); memcpy(e, &nl, 4); memcpy(e + 4, &ns, 4); memcpy(e + 8, &off, 8); memcpy(e + 0x10, &needle_off, 8); memcpy(e + 0x18, &edit, 4); }
static void file_table(uint8_t tab[0x40 * NFILES]) {
    for (int i = 0; i < NFILES; i++) tab_entry(tab + 0x40 * i, FILES[i].needle, 0, i * (uint64_t)EDIT_CAP, NEEDLES + NEEDLE_MAX * i, 1);
}
static void apps_unplace(void) { g_abump = TOTAL; for (int k = 0; k < PH_MAXAPPS; k++) A[k].sbuf = 0; }
// ---- is this the game build the hooks are for? ----
// The title's content version (its param.json) and a CRC-32C of 64 code bytes after each hook site (never patched:
// the jmp is the 8 bytes before them). Another build: the session is refused with one log line. A site CRC of 0 here
// is not pinned yet: logged, not checked.
#define GAME_VERSION "01.002.001"
#define PARAM "/system_data/priv/appmeta/" TITLE "/param.json"
static const struct { const char *name; uint64_t site; uint32_t crc; } SITES[] = {
    {"load", SITE, 0xe396e7eb}, {"event", ESITE, 0x70acf1b9}, {"walker", WSITE, 0xc46425f2}, {"notify", NSITE, 0x61d0b7da}};
static uint32_t crc32c(const uint8_t *b, size_t n) {
    uint32_t c = 0xffffffffu;
    for (size_t i = 0; i < n; i++) { c ^= b[i]; for (int k = 0; k < 8; k++) c = c & 1 ? (c >> 1) ^ 0x82f63b78u : c >> 1; }
    return ~c;
}
static int game_build_ok(void) {   // 1 ok, 0 another build, -1 code not readable yet
    char b[4096] = "", v[32] = ""; FILE *f = fopen(PARAM, "r");
    if (f) { size_t n = fread(b, 1, sizeof b - 1, f); b[n] = 0; fclose(f); }
    const char *k = strstr(b, "\"contentVersion\"");
    if (k && (k = strchr(k + 16, '"'))) { size_t n = strcspn(k + 1, "\""); if (n < sizeof v) { memcpy(v, k + 1, n); v[n] = 0; } }
    if (v[0] && strcmp(v, GAME_VERSION)) { L("game version %s: this phoned is for %s - off for this session", v, GAME_VERSION); return 0; }
    for (size_t i = 0; i < sizeof SITES / sizeof SITES[0]; i++) {
        uint8_t c[64]; if (prw(SITES[i].site + 8, c, sizeof c, 0)) return -1;
        uint32_t x = crc32c(c, sizeof c);
        if (!SITES[i].crc) { static int said[8]; if (!said[i]++) L("%s site code crc %08x (not pinned)", SITES[i].name, x); }
        else if (x != SITES[i].crc) { L("%s site code is not this build's (crc %08x, expected %08x) - off for this session", SITES[i].name, x, SITES[i].crc); return 0; }
    }
    if (!v[0]) { static int said; if (!said++) L("game version not readable (%s): going by the site code only", PARAM); }
    return 1;
}
static int install(void) {   // into one game session; 0 = hooks in (or adopted), -1 = retry, -2 = refused this session
    { int ok = game_build_ok(); if (ok < 0) return -1; if (!ok) return -2; }
    uint8_t sa[8], sb[8], ja[8], jb[8], cave[LOAD_MAX], ecave[100], tab[0x40 * NFILES];
    int cn = hexb(LOAD_HEX, cave, sizeof cave), en = hexb(EV_HEX, ecave, sizeof ecave);
    if (cn < 0 || en < 0) { L("load/event cave too big"); return -2; }
    jmp_at(ja, ORIG, SITE, CAVE, 1); jmp_at(jb, EORIG, ESITE, ECAVE, 1);
    if (prw(SITE, sa, 8, 0) || prw(ESITE, sb, 8, 0)) return -1;              // code not paged in yet
    file_table(tab); apps_unplace();
    if (!memcmp(sa, ja, 8)) {                                                // an earlier run in this session
        uint8_t now_[LOAD_MAX]; if (prw(CAVE, now_, cn, 0) || memcmp(now_, cave, cn)) { L("load hook present with other code (an older phoned): restart the game"); return -2; }
        L("adopted the hooks of an earlier run: re-arming with this build's files");
        if (memcmp(sb, jb, 8)) { if (memcmp(sb, EORIG, 8) || prw(ECAVE, ecave, en, 1) || prw(ESITE, jb, 8, 1)) L("event hook not installed"); }
        // a fresh allocation on the next load (the old buffer is leaked: a swap in flight may still be reading it)
        if (w32(NTAB, 0) || w32(READY, 0) || w32(ALLOC, TOTAL + APPAREA) || w64(BUF, 0) || w32(CLAIM, 0) || dw(TAB, tab, sizeof tab) || w32(NTAB, NFILES)) { L("re-arm failed"); return -1; }
        uint32_t prev = rdw(APPID);
        if (prev != HOST_ID) {        // an older single-app runtime ran in this session: drop its models and grid entry
            if (w32(GREQ, 0) || w32(GN, 0) || w32(AREQ, 0) || w64(AENT, 0) || w64(AENT2, 0) || w64(MENT, 0) || w64(MENT + 8, 0) || w64(MENT4, 0) || w32(APPID, HOST_ID)) return -1;
            L("took over from app %x: its models and grid entry are dropped", prev); }
        w32(GREQ, 0); w32(GN, 0);
        install_wk(); install_nt();
        return 0;
    }
    if (memcmp(sa, ORIG, 8)) { L("load site not original: off"); return -2; }
    if (memcmp(sb, EORIG, 8) && memcmp(sb, jb, 8)) { L("event site not original: off"); return -2; }
    uint8_t cur[0x40 + LOAD_MAX];   // the load cave's area (+0x40 before it) must be free or hold this cave (site original: unreferenced)
    if (prw(CAVE - 0x40, cur, sizeof cur, 0) || !(allz(cur, sizeof cur) || (allz(cur, 0x40) && !memcmp(cur + 0x40, cave, cn)))) { L("load cave area not free: off"); return -2; }
    if (memcmp(sb, jb, 8)) { uint8_t c2[0x80]; if (prw(ECAVE, c2, sizeof c2, 0) || !(allz(c2, sizeof c2) || !memcmp(c2, ecave, en))) { L("event cave area not free: off"); return -2; } }
    // control block: zeroed, except our registered models (root names can't be registered twice per session)
    static uint8_t z[CTL_N], keep[0x100], keep2[0x30]; int kept = 0;
    if (!dr(CTL + 0xf80, keep, sizeof keep) && *(uint32_t *)keep == 9 && *(uint64_t *)(keep + 0x58) && rdw(APPID) == HOST_ID) kept = 1;
    if (kept) dr(MENT, keep2, sizeof keep2);
    if (dw(CTL, z, sizeof z)) { L("control block not writable"); return -1; }
    if (kept) { dw(CTL + 0xf80, keep, sizeof keep); dw(MENT, keep2, sizeof keep2); L("kept the registered models across the reinstall"); }
    if (w32(APPID, HOST_ID) || dw(TAB, tab, sizeof tab) || w32(NTAB, NFILES) || w32(ALLOC, TOTAL + APPAREA)) return -1;
    if (prw(CAVE, cave, cn, 1) || prw(ECAVE, ecave, en, 1)) { L("cave write failed"); return -1; }
    int e = prw(SITE, ja, 8, 1); if (memcmp(sb, jb, 8)) e |= prw(ESITE, jb, 8, 1);
    L("hooks in (rc %d): %d framework files, %u bytes to allocate", e, NFILES, TOTAL + APPAREA);
    if (!e) { install_wk(); install_nt(); }
    return e ? -1 : 0;
}
static int fill(void) {          // BUF comes from the game's operator new on the next file load
    uint64_t b = rq(BUF); if (!b) return 1;
    if (rdw(READY) == 1) return 0;
    static char nd[TOTAL - NEEDLES], chk[sizeof nd];   // the needles the cave finds files by (BUF + NEEDLES .. TOTAL)
    memset(nd, 0, sizeof nd);
    for (int i = 0; i < NFILES; i++) strncpy(nd + NEEDLE_MAX * i, FILES[i].needle, NEEDLE_MAX - 1);
    strncpy(nd + (NEEDLE_SB - NEEDLES), SB_NEEDLE, NEEDLE_MAX - 1);
    for (int i = 1; i < NPAGES; i++) strncpy(nd + (NEEDLE_PAGE(i) - NEEDLES), PAGE_NEEDLE[i], NEEDLE_MAX - 1);   // (page 0: SB)
    if (dw(b + NEEDLES, nd, sizeof nd) || dr(b + NEEDLES, chk, sizeof chk) || memcmp(nd, chk, sizeof nd)) { L("buffer write failed"); return -1; }
    w32(READY, 1); L("buffer %lx filled, swaps armed", (unsigned long)b); return 0;
}
static void uninstall(void) {
    unhook(SITE, ORIG, CAVE, 1); unhook(ESITE, EORIG, ECAVE, 1); unhook(WSITE, WORIG, WCAVE, 2); unhook(NSITE, NORIG, NCAVE, 1);
    L("hooks removed");
}
// the game keeps the first screen of a name it showed this session: a different build of it (an update) later made it
// exit (0x8b). Per game: the build each app showed first and its latest bytes; a later build is shown those until a restart
static void stale_write(void);
static struct seen { char slug[24]; uint32_t build, ssize; int npages; uint32_t poff[PH_MAXPAGES], psz[PH_MAXPAGES]; uint8_t *screen; } g_seen[PH_MAXAPPS];
static void seen_reset(void) {   // a new game: nothing shown yet, apps kept on an old build get their own screen back
    for (int i = 0; i < PH_MAXAPPS; i++) free(g_seen[i].screen); memset(g_seen, 0, sizeof g_seen);
    for (int k = 0; k < PH_MAXAPPS; k++) { struct app *a = &A[k]; if (!a->used || !a->stale || !a->own) continue;
        free(a->screen); a->screen = a->own; a->own = NULL; a->ssize = a->sgot = a->osize; a->npages = a->onp;
        memcpy(a->poff, a->opoff, sizeof a->poff); memcpy(a->psz, a->opsz, sizeof a->psz); a->stale = 0; a->sbuf = 0;
        L("app %s: its own screen again (a new game)", a->slug); }
    stale_write();
}
static void seen_check(struct app *a) {
    if (a->stale) return;
    if (!a->build) return;   // no build id: a Needs screen (a requirement missing: client.c), or an app from before build ids - not tracked (FruityFish's Needs screen and its app are one build)
    struct seen *s = NULL, *e = NULL;
    for (int i = 0; i < PH_MAXAPPS; i++) { if (g_seen[i].screen && !strncmp(g_seen[i].slug, a->slug, 24)) s = &g_seen[i]; else if (!g_seen[i].screen && !e) e = &g_seen[i]; }
    if (s && s->build != a->build) {
        uint8_t *c = malloc(s->ssize); if (!c) return;
        memcpy(c, s->screen, s->ssize); a->own = a->screen; a->osize = a->ssize; a->onp = a->npages; memcpy(a->opoff, a->poff, sizeof a->opoff); memcpy(a->opsz, a->psz, sizeof a->opsz);
        a->screen = c; a->ssize = a->sgot = s->ssize; a->npages = s->npages;
        memcpy(a->poff, s->poff, sizeof a->poff); memcpy(a->psz, s->psz, sizeof a->psz); a->stale = 1; stale_write();
        L("app %s: updated, but the game showed its old build this session: that one stays until the game restarts", a->slug); return;
    }
    if (!s) s = e; if (!s) return;
    uint8_t *c = malloc(a->ssize); if (!c) return;
    memcpy(c, a->screen, a->ssize); free(s->screen); s->screen = c;
    memcpy(s->slug, a->slug, 24); s->build = a->build; s->ssize = a->ssize; s->npages = a->npages; memcpy(s->poff, a->poff, sizeof s->poff); memcpy(s->psz, a->psz, sizeof s->psz);
}
// app screens: copied into the app area once per buffer; the dev-app screen entry (TAB[3]) points at the active app's
static int place_screen(struct app *a) {
    uint64_t b = rq(BUF); if (!b || !a->ready) return -1;
    if (a->sbuf == b) return 0;
    seen_check(a);
    if (g_abump + a->ssize > TOTAL + APPAREA) { L("app area full: %s not placed", a->slug); return -1; }
    if (dw(b + g_abump, a->screen, a->ssize)) return -1;
    a->soff = g_abump; a->sbuf = b; g_abump = (g_abump + a->ssize + 63) & ~63ull;
    L("screen of %s at +%lx (%u bytes)", a->slug, (unsigned long)a->soff, a->ssize); return 0;
}
static int g_tab3 = -2;           // app * 16 + page whose screen TAB[3] holds (-1: none)
static int g_page;                // the page about to open (its tab / About has focus: ui.page_link focus events)
// Pages (framework launcher): app_sandbox_main is page 0, loaded when the app opens and kept under the others; page
// i >= 1 has a screen of its own (framework.PAGE_SCENES: a spare game screen; the game caches a screen until the app
// is left, so a shared one came back as the old page). TAB[3] matches app_sandbox_main and holds the active app's
// page 0; TAB[0], free once the launcher is in (loaded once per session, at boot: g_alt), is armed for page i's screen
// with page i when its tab gets focus, and disarmed after that screen loads.
static int g_alt, g_armed = -1;
// L1 / R1 (App tab_hotkey): page p's hotkey opens p + 1 (page 0 after the last tab, or from a page that isn't a tab), with
// no focus first, so that page is armed ahead: after a load of page p, its next; after going home, page 1.
static int tab_next(int k, int p) { if (k < 0 || !A[k].tabs || A[k].single) return -1; int n = p + 1 < A[k].tabs ? p + 1 : 0; return n ? n : 1; }
static void screen_switch(int k) {
    int want = k >= 0 ? k * 16 : -1;
    if (want == g_tab3 || rdw(READY) != 1) return;
    uint8_t e[0x40];
    if (k >= 0 && !place_screen(&A[k])) {
        tab_entry(e, SB_NEEDLE, A[k].psz[0], A[k].soff + A[k].poff[0], NEEDLE_SB, 0);
        w32(READY, 0);                    // a matching load waits meanwhile (bounded) instead of reading a half-written entry
        dw(TAB + 0x40 * 3, e, 0x30); w32(NTAB, 4); w32(READY, 1);
        g_tab3 = want; L("app screen -> %s", A[k].slug);
    } else if (k < 0) { w32(NTAB, 3); g_tab3 = -1; }
}
static void page_arm(int k, int i) {     // TAB[0] <- page i of app k for page i's screen (i = 0: disarm)
    if (!g_alt || rdw(READY) != 1) return;
    uint8_t e[0x40]; int ok = k >= 0 && i > 0 && i < A[k].npages && A[k].sbuf == rq(BUF);
    if (ok) tab_entry(e, PAGE_NEEDLE[i], A[k].psz[i], A[k].soff + A[k].poff[i], NEEDLE_PAGE(i), 0);
    else memset(e, 0, sizeof e);          // no needle: matches nothing
    w32(READY, 0); dw(TAB, e, 0x30); w32(READY, 1);
    g_armed = ok ? i : -1; if (ok) L("page %d of %s armed", i, A[k].slug);
}
// The framework files: the cave posts the original the game is loading (state 4) and waits; the host runs the file's
// edit program on a copy (edit.c) and answers 1 (made, at BUF + off) or 2 (failed: the game keeps its own file).
#include "edit.c"
#define ORIG_MAX (1u << 20)
static void edit_poll(void) {
    static uint8_t *orig, *out, *work; static const size_t WORK = 24u << 20;
    if (!orig && !(orig = malloc(ORIG_MAX), out = malloc(EDIT_CAP), work = malloc(WORK), orig && out && work)) { L("no memory for edits"); return; }
    uint64_t b = rq(BUF); if (!b) return;
    for (int i = 0; i < NFILES && i < (int)rdw(NTAB); i++) {
        uint64_t te = TAB + 0x40 * i; uint8_t e[0x40];
        if (dr(te, e, sizeof e)) return;
        uint32_t edit = *(uint32_t *)(e + 0x18), st = *(uint32_t *)(e + 0x20), req = *(uint32_t *)(e + 0x1c), os = *(uint32_t *)(e + 0x24);
        uint64_t op = *(uint64_t *)(e + 0x38), off = *(uint64_t *)(e + 8);
        if (!edit || st != 4) continue;
        double t0 = phone_now();
        if (os > ORIG_MAX || dr(op, orig, os)) { L("%s: the original (%u bytes) could not be read", FILES[i].name, os); w32(te + 0x20, 2); continue; }
        if (rdw(te + 0x20) != 4 || rdw(te + 0x1c) != req) { L("%s: the load gave up while it was read", FILES[i].name); continue; }   // copy not trusted
        int n = edit_run(FILES[i].prog, FILES[i].proglen, orig, os, out, EDIT_CAP, work, WORK);
        if (n < 0) { L("%s: not edited (%s): the game keeps its own", FILES[i].name, edit_why()); w32(te + 0x20, 2); continue; }
        if (dw(b + off, out, n) || w32(te + 4, n)) { L("%s: buffer write failed", FILES[i].name); w32(te + 0x20, 2); continue; }
        w32(te + 0x20, 1);
        L("made %s from the game's own (%u -> %d bytes, %.1f ms)", FILES[i].name, os, n, (phone_now() - t0) * 1000);
    }
}

// ---- the two models: objects of the home screen's hint-widget class, registered as binding roots ----
// fields (offsets from the object): +8 int _widgetHeaderText, +0x10 RawText _widgetHeaderRawText,
//                                   +0x18 int _widgetSubheaderText, +0x20 RawText _widgetSubheaderRawText
// app ints 0..2 = PhoneApp +8, PhoneApp +0x18, PhoneAppUI +8; int 3 (PhoneAppUI +0x18) = a custom app has grid focus
// app texts 0..2 = PhoneApp +0x10, PhoneApp +0x20, PhoneAppUI +0x10; text 3 (PhoneAppUI +0x20) = the focused app's name
static uint64_t g_htype;
static int g_mstate, g_mreg; static double g_mt;   // model 0: 0 idle, 1 class read, 2 alloc requested, 4 ready, 9 failed
static int g_ust[5]; static double g_ut[5];   // models 1..4: 0 idle, 2 allocating, 4 ready, 9 failed
// A request the cave hasn't taken yet (AREQ still 1 or 5) is not a failure: the cave runs on the script thread, which
// can be quiet for a while as the game starts (it was, for over 10 s: no apps that session). Failures before a model's
// name is registered are retried (MRETRY times, MRETRY_S apart); after that a name can't be registered again.
#define MRETRY 5
#define MRETRY_S 5.0
static int g_mlost; static int g_mretry, g_mcan, g_uretry[5], g_ucan[5], g_gretry; static double g_gfail;
static int areq_idle(void) { uint32_t r = rdw(AREQ); return r != 1 && r != 2 && r != 5 && r != 8; }
static void waiting(const char *what, double since, double t) {   // logged at 10 s, then every minute
    static double last; if (t - since > 10 && t - last > 60) { last = t; L("%s: still waiting for the game's script thread (%.0f s)", what, t - since); } }
static int g_gbusy;                        // grid objects being allocated: ATYPE is not the model class meanwhile
// ty = the model class: g_htype once known (ATYPE is switched to the grid item/box types while g_gbusy, so checking
// against it then reported a live model as gone - and disabled every app - when an app registered mid-session)
static int ent_ok(uint64_t e) { uint64_t cur = e ? rq(e) : 0, p = cur & ((1ull << 56) - 1), ty = g_htype ? g_htype : rq(ATYPE);
    return (cur >> 56) && heap(p) && ty >> 40 == 0x8 && rq(p) == ty; }
static void sync_reset(void);
static void model_tick(double t) {
    if (!g_nt) return;
    if (g_mstate == 0) {
        if (rdw(AREQ) == 9 && rdw(APPID) == HOST_ID && ent_ok(rq(AENT))) {
            g_mstate = 4; g_mreg = 1; sync_reset(); L("model: adopted %s", MODEL0); return; }
        if (!g_htype) return;
        if (dw(ATYPE, &g_htype, 8)) return;
        w32(AREQ, 5); g_mstate = 1; g_mt = t; L("model: reading class %lx", (unsigned long)g_htype); return;
    }
    if (g_mstate == 9) {
        if (g_mcan && g_mretry < MRETRY && t - g_mt > MRETRY_S && areq_idle()) {
            g_mretry++; g_mcan = 0; g_mstate = 0; L("model: retrying (%d of %d)", g_mretry, MRETRY); }
        return;
    }
    if (g_mstate == 1) {
        uint32_t r = rdw(AREQ);
        if (r == 5) { waiting("model: class read", g_mt, t); return; }
        if (r != 6) { if (t - g_mt > 10) { L("model: class read timed out (%u)", r); g_mstate = 9; g_mcan = 1; g_mt = t; } return; }
        uint8_t ty[0x80]; dr(TCOPY, ty, sizeof ty);
        uint16_t size = ty[0x70] | ty[0x71] << 8;
        if (size != 0x20 && size != 0x28) { L("model: unexpected class size %u", size); g_mstate = 9; w32(AREQ, 0); return; }
        uint64_t init[4] = {0, 0, 0, 0}, z3[3] = {0, 0, 0};
        if (w64(TCOPY + 0x70, 0) || w32(ASEL, 0) || dw(AENT2, z3, sizeof z3)) return;
        if (dw(AINIT, init, sizeof init) || w32(AZERO, 0x20) || w32(ANAME, 0)) return;
        w32(AREQ, 1); g_mstate = 2; g_mt = t; L("model: allocation requested"); return;
    }
    if (g_mstate == 2) {
        uint32_t r = rdw(AREQ);
        if (r == 4) { L("model: allocation failed"); g_mstate = 9; g_mcan = 1; g_mt = t; w32(AREQ, 9); return; }
        if (r == 1) { waiting("model: allocation", g_mt, t); return; }
        if (r != 3) { if (t - g_mt > 10) { L("model: allocation timed out (%u)", r); g_mstate = 9; } return; }   // stuck in the cave: no retry
        uint64_t hp = rq(AHEAP), base = rq(hp + 0x1620 + 8); uint32_t stride = rdw(hp + 0x1620 + 0x14), cnt = rdw(hp + 0x1620 + 0x38);
        if (stride != 8 || cnt > 4000000 || !base) { L("model: unexpected handle table"); g_mstate = 9; g_mcan = 1; g_mt = t; w32(AREQ, 9); return; }
        uint64_t e = base + (uint64_t)(rdw(AHIDX) & 0xffff) * 8;
        if (!(rq(e) >> 56)) { L("model: handle entry not live"); g_mstate = 9; g_mcan = 1; g_mt = t; w32(AREQ, 9); return; }
        w64(AENT, e); g_mstate = 4; return;
    }
    if (g_mstate == 4 && !g_mreg) {
        uint32_t r = rdw(AREQ);
        if (r == 3) { w32(ANAME, joaat_cs(MODEL0)); w32(AREQ, 8); return; }
        if (r == 9) { g_mreg = 1; sync_reset(); L("model: %s registered", MODEL0); }
        return;
    }
    static double tc; if (g_mstate == 4 && t - tc > 1) { tc = t;
        if (!g_gbusy && !ent_ok(rq(AENT))) { L("model: object gone (the game reloaded the phone): making it again"); w64(AENT, 0); g_mstate = 9; g_mlost = 1; } }
}
static const char *const MNAME[5] = {MODEL0, MODEL1, MODEL2, MODEL3, MODEL4};
static uint64_t ment(int k) { return k == 0 ? AENT : k == 1 ? AENT2 : k == 4 ? MENT4 : MENT + (k - 2) * 8; }   // handle-entry cell of model k
static void ui_tick(double t) {            // models 1..3 (one at a time), once model 0 is registered
    if (g_gbusy || g_mstate != 4 || !g_mreg) return;
    for (int k = 1; k < 5; k++) {
        if (g_ust[k] == 9 && g_ucan[k] && g_uretry[k] < MRETRY && t - g_ut[k] > MRETRY_S && rdw(AREQ) == 9) {
            g_uretry[k]++; g_ucan[k] = 0; g_ust[k] = 0; L("model: %s retrying (%d of %d)", MNAME[k], g_uretry[k], MRETRY); }
        if (g_ust[k] == 4 || g_ust[k] == 9) continue;
        if (g_ust[k] == 0) {
            if (rdw(APPID) == HOST_ID && ent_ok(rq(ment(k)))) { g_ust[k] = 4; sync_reset(); L("model: adopted %s", MNAME[k]); return; }
            if (rdw(AREQ) != 9 || rdw(WREQ) || rdw(TREQ)) return;
            uint64_t init[4] = {0, 0, 0, 0};
            uint64_t slot = k == 1 ? AENT2 + 8 : MSLOT + (k - 2) * 8;   // (AENT2 + 8 = HSLOT2)
            if (w64(ment(k), 0) || w64(slot, 0) || dw(AINIT, init, sizeof init) || w32(AZERO, 0x20) || w32(ANAME, joaat_cs(MNAME[k]))
                || w32(ASEL, k == 1 ? 1 : k + 2)) return;
            w32(AREQ, 1); g_ust[k] = 2; g_ut[k] = t; return;
        }
        uint32_t r = rdw(AREQ);           // g_ust[k] == 2
        if (r == 3) {
            uint64_t hp = rq(AHEAP), base = rq(hp + 0x1620 + 8); uint32_t stride = rdw(hp + 0x1620 + 0x14);
            uint64_t e = base + (uint64_t)(rdw(AHIDX) & 0xffff) * 8;
            if (stride == 8 && base && ent_ok(e)) { w64(ment(k), e); g_ust[k] = 4; sync_reset(); L("model: %s registered", MNAME[k]); }
            else { L("model: %s handle entry not live", MNAME[k]); g_ust[k] = 9; }
            w32(ASEL, 0); w32(AREQ, 9); return;
        }
        if (r == 1) { waiting(MNAME[k], g_ut[k], t); return; }
        if (r == 4 || t - g_ut[k] > 10) {    // 4: failed before its name was registered (retried); else stuck in the cave
            L("model: %s allocation failed (%u)", MNAME[k], r); g_ust[k] = 9; g_ucan[k] = r == 4; g_ut[k] = t; w32(ASEL, 0); w32(AREQ, 9); }
        return;
    }
    static double tc; if (t - tc > 1) { tc = t;
        for (int k = 1; k < 5; k++) if (g_ust[k] == 4 && !ent_ok(rq(ment(k)))) { L("model: %s gone", MNAME[k]); w64(ment(k), 0); g_ust[k] = 9; } }
}
static int live(void) { return g_mstate == 4 && g_mreg && g_ust[1] == 4; }
static int mready(int m) { return m < 2 ? live() : live() && g_ust[m] == 4; }

// ---- the values: ints/texts 0..3 = PhoneApp, PhoneAppUI (the active app's + focus flag and name),
//      4..7 = PhoneCard, PhoneCardUI (the card app's: progress, max, glyph + 1, art + 1 / title, subtitle, name, -);
//      8 = PhoneNav (the active app's page: single-screen apps show the panel of that page).
//      value i is model i / 2 at offset (ints) 8 / 0x18, (texts) 0x10 / 0x20. Sent when the cave is idle.
#define NV 10
#define VMOD(i) ((i) >> 1)
#define ISLOT(i) ((i) < 3 ? (i) : 9)   // app int i -> value slot (int 3: PhoneNav's second int)
#define TSLOT(i) ((i) < 3 ? (i) : (i) == 3 ? 7 : (i) + 4)   // app text i -> value slot (text 3: the card UI model's spare subheader)
#define IOFF(i) ((i) & 1 ? 0x18 : 0x08)
#define TOFF(i) ((i) & 1 ? 0x20 : 0x10)
static int32_t g_iv[NV]; static uint8_t g_iset[NV], g_isent[NV];
static char g_tv[NV][PH_TEXTLEN]; static uint8_t g_tset[NV], g_tsent[NV];
static void set_int(int i, int32_t v) { if (g_iset[i] && g_iv[i] == v) return; g_iv[i] = v; g_iset[i] = 1; g_isent[i] = 0; }
static void set_text(int i, const char *s) {
    char b[PH_TEXTLEN]; memset(b, 0, sizeof b); strncpy(b, s, sizeof b - 1);
    if (g_tset[i] && !strcmp(b, g_tv[i])) return;
    memcpy(g_tv[i], b, sizeof b); g_tset[i] = 1; g_tsent[i] = 0;
}
static void sync_reset(void) { memset(g_isent, 0, sizeof g_isent); memset(g_tsent, 0, sizeof g_tsent); }
static void values_sync(void) {
    if (g_gbusy || !live()) return;
    if (!rdw(WREQ)) {
        for (int m = 0; m < 5; m++) {
            if (!mready(m)) continue;
            uint64_t wl[4] = {0, 0, 0, 0}; int n = 0, idx[2];
            for (int i = 2 * m; i < 2 * m + 2; i++) if (g_iset[i] && !g_isent[i]) {
                wl[n * 2] = IOFF(i); wl[n * 2 + 1] = (uint64_t)(uint32_t)g_iv[i]; idx[n++] = i; }
            if (!n) continue;
            if (!w32(WSEL, m) && !dw(WLIST, wl, sizeof wl) && !w32(WREQ, 1)) for (int k = 0; k < n; k++) g_isent[idx[k]] = 1;
            break;
        }
    }
    if (!rdw(TREQ)) {                       // up to 4 short texts per request (4 TXT buffers of 0x80); a long one goes
        uint32_t dst[4] = {0}; int n = 0, idx[4];   // alone, across all 4 (they are contiguous: the cave reads to the NUL)
        for (int i = 0; i < NV && n < 4; i++) if (g_tset[i] && !g_tsent[i] && mready(VMOD(i))) {
            int lng = strlen(g_tv[i]) >= 0x80;
            if (lng && n) continue;         // the next request
            if (dw(TXT + n * 0x80, g_tv[i], lng ? 4 * 0x80 : 0x80)) return;
            dst[n] = (uint32_t)VMOD(i) << 16 | TOFF(i); idx[n++] = i;
            if (lng) break; }
        if (n && !dw(TDST, dst, sizeof dst) && !w32(TREQ, 1)) for (int k = 0; k < n; k++) g_tsent[idx[k]] = 1;
    }
}
static void set_active(int k) {            // app k's values become the shared ones (its screen opens next)
    if (k == g_active) return;
    g_active = k;
    if (k < 0) return;
    for (int i = 0; i < PH_INTS; i++) if (!(A[k].single && ISLOT(i) == 9)) set_int(ISLOT(i), A[k].iv[i]);   // (single: slot 9 is the focus page)
    for (int i = 0; i < PH_TEXTS; i++) set_text(TSLOT(i), A[k].tv[i]);
    set_text(3, A[k].name);
}
static void card_update(void) {            // the card shows the first ready app that asked for it
    if (g_card >= 0 && !(A[g_card].used && A[g_card].ready && A[g_card].card && !A[g_card].card_off)) g_card = -1;
    if (g_card < 0) for (int k = 0; k < PH_MAXAPPS && g_card < 0; k++) if (A[k].used && A[k].ready && A[k].card && !A[k].card_off) { g_card = k; L("card: %s", A[k].slug); }
    if (g_card < 0) { set_int(6, 0); if (g_focus == 2) { g_focus = 0; set_int(3, 0); } return; }
    struct app *a = &A[g_card]; char up[48]; size_t i = 0;
    for (; a->name[i] && i < sizeof up - 1; i++) up[i] = a->name[i] >= 'a' && a->name[i] <= 'z' ? a->name[i] - 32 : a->name[i];
    up[i] = 0;
    set_int(4, a->iv[0]); set_int(5, a->iv[1]); set_int(6, a->glyph + 1 + (a->card_hotkey ? CARD_HOTKEY : 0));   // + Triangle opens it
    set_int(7, a->card_art | (a->card & 2 ? CARD_CONTROLS | (a->iv[2] & 1 ? CARD_PLAYING : 0) : 0));   // + transport button state
    set_text(4, a->tv[0]); set_text(5, a->tv[1]); set_text(6, up);
}

// ---- home grid entries: one item + box per app (made once per session and id), appended by the G cave ----
static uint64_t g_gobj, g_goff, g_gity, g_gbty;
struct gobj { uint32_t id; uint64_t item_e, box_e; };
static struct gobj GO[32]; static int g_ngo;
static void grid_seen(uint64_t o, uint64_t off) {
    if (!heap(o) || off > 0x400 || (o == g_gobj && off == g_goff)) return;
    g_gobj = o; g_goff = off; L("grid: app list on %lx +%lx", (unsigned long)o, (unsigned long)off);
    uint64_t go[3] = {o, off + 8, rq(o)}; dw(GOBJ, go, sizeof go);
}
static void grid_learn(double t) {
    static double tg; static uint64_t lastl; if (!g_gobj || g_gity || t - tg < 1) return; tg = t;
    uint64_t l = rq(g_gobj + g_goff + 8); if (l == lastl || !heap(l)) return; lastl = l;
    uint64_t lo[3]; if (dr(l, lo, sizeof lo)) return;
    uint64_t d = lo[1]; if (!heap(d) || (uint32_t)lo[2] != 14) return;
    uint64_t dq[5 + 14]; if (dr(d, dq, sizeof dq)) return;
    if (dq[4] >> 40 != 0x8) return;
    uint64_t b13 = dq[5 + 13], it13 = heap(b13) ? rq(b13 + 8) : 0, b0 = dq[5], it0 = heap(b0) ? rq(b0 + 8) : 0;
    if (!heap(it13) || !heap(it0) || rq(it0) >> 40 != 0x8) return;
    uint64_t ty[2] = {rq(it0), dq[4]}; uint32_t last = rdw(it13 + 8);
    g_gity = ty[0]; g_gbty = ty[1];
    w64(GLTY, lo[0]); dw(GITY, ty, 16); w32(GLAST, last);
    L("grid: types list %lx item %lx box %lx, last app %08x", (unsigned long)lo[0], (unsigned long)g_gity, (unsigned long)g_gbty, last);
}
static uint64_t handle_entry(uint64_t slot) {
    uint64_t hp = rq(AHEAP), base = rq(hp + 0x1620 + 8); uint32_t stride = rdw(hp + 0x1620 + 0x14), cnt = rdw(hp + 0x1620 + 0x38);
    uint32_t idx = (rdw(slot) >> 4) & 0xffff; if (stride != 8 || !base || idx >= cnt) return 0;
    uint64_t e = base + (uint64_t)idx * 8; return (rq(e) >> 56) ? e : 0; }
// the grid's order: FruitBasket first, then by name (apps register in whatever order they start: a stable order)
static int grid_before(int a, int b) {
    int fa = !strcmp(A[a].slug, "fruitbasket"), fb = !strcmp(A[b].slug, "fruitbasket");
    if (fa != fb) return fa;
    int c = strcasecmp(A[a].name, A[b].name); return c ? c < 0 : strcmp(A[a].slug, A[b].slug) < 0;
}
static struct gobj *gobj_of(uint32_t id) { for (int i = 0; i < g_ngo; i++) if (GO[i].id == id) return &GO[i]; return NULL; }
static int g_gpend, g_inapp;   // GTAB changed: GGEN (an open phone's list) once no app is on screen (its icons would draw over it)
static int g_gstate; static double g_gt; static uint64_t g_gsavety; static uint32_t g_gid; static uint64_t g_gitem;
static int grid_publish(const uint64_t *tab, int n) {
    if (!n) {
        uint32_t previous = 0, appended = 0;
        if (dr(GN, &previous, sizeof previous) || dr(GCNT, &appended, sizeof appended)) return -1;
        // Fresh control block: there are no custom tiles to publish or remove.
        // GN preserves a pending list; GCNT also covers an adopted host's list.
        if (!previous && !appended) { g_gdirty = 0; return 0; }
    }
    if (w32(GREQ, 0) || (n && dw(GTAB, tab, (size_t)n * 16)) || w32(GN, (uint32_t)n) || w32(GREQ, 1)) return -1;
    g_gdirty = 0; g_gpend = 1;
    return 1;
}
static void grid_tick(double t) {          // make the objects apps still lack (one request at a time), then publish GTAB/GN
    if (!g_gity || !g_gbty || !live()) return;
    if (g_gstate == 9) {                     // grid objects are unnamed: a failure can always be retried
        if (g_gretry < MRETRY && t - g_gfail > MRETRY_S && rdw(AREQ) == 9) { g_gretry++; g_gstate = 0; L("grid: retrying (%d of %d)", g_gretry, MRETRY); }
        return;
    }
    if (g_gstate == 1 || g_gstate == 2) {   // waiting for the item (1) or the box (2) of app id g_gid
        uint32_t r = rdw(AREQ); int box = g_gstate == 2;
        if (r == 1) { waiting("grid", g_gt, t); return; }
        if (r != 3 && r != 4 && t - g_gt < 10) return;
        uint64_t e = r == 3 ? handle_entry(HSLOT3 + (box ? 8 : 0)) : 0;
        w64(ATYPE, g_gsavety); w32(ASEL, 0); w32(AREQ, 9); g_gbusy = 0;
        if (!e) { L("grid: %s allocation failed (AREQ %u)", box ? "box" : "item", r); g_gstate = 9; g_gfail = t; return; }
        if (!box) { g_gitem = e; g_gstate = 0; goto request_box; }
        if (g_ngo < 32) { GO[g_ngo].id = g_gid; GO[g_ngo].item_e = g_gitem; GO[g_ngo].box_e = e; g_ngo++; }
        g_gstate = 0; g_gdirty = 1; L("grid: entry objects for app %x", g_gid); return;
    }
    for (int k = 0; k < PH_MAXAPPS; k++) {
        if (!A[k].used || !A[k].ready || gobj_of(A[k].id)) continue;
        if (rdw(AREQ) != 9 || rdw(WREQ) || rdw(TREQ)) return;
        g_gid = A[k].id; g_gitem = 0;
        uint64_t init[4] = {8, A[k].id, 0x18, 0x100}, ty = g_gity;     // item: {id, label 0}, enabled
        g_gsavety = rq(ATYPE); g_gbusy = 1;
        // a fresh slot every time: the game's strong-handle call may reuse the handle a slot already holds
        if (w64(HSLOT3, 0) || dw(ATYPE, &ty, 8) || dw(AINIT, init, sizeof init) || w32(AZERO, 0x18) || w32(ANAME, 0) || w32(ASEL, 2)) {
            w64(ATYPE, g_gsavety); g_gbusy = 0; g_gstate = 9; g_gfail = t; return; }
        w32(AREQ, 1); g_gstate = 1; g_gt = t; return;
    }
    if (g_gpend && !g_inapp) {
        uint32_t generation = 0;
        if (dr(GGEN, &generation, sizeof generation) || w32(GGEN, generation + 1)) return;
        g_gpend = 0; L("grid: the home screen's list updated");
    }
    if (!g_gdirty) return;
    uint64_t tab[PH_MAXAPPS * 2]; int n = 0, ord[PH_MAXAPPS], no = 0;
    for (int k = 0; k < PH_MAXAPPS; k++) if (A[k].used && A[k].ready && gobj_of(A[k].id)) ord[no++] = k;
    for (int i = 1; i < no; i++) for (int j = i; j > 0 && grid_before(ord[j], ord[j - 1]); j--) { int x = ord[j]; ord[j] = ord[j - 1]; ord[j - 1] = x; }
    for (int i = 0; i < no; i++) { struct gobj *g = gobj_of(A[ord[i]].id); tab[n * 2] = g->item_e; tab[n * 2 + 1] = g->box_e; n++; }
    if (grid_publish(tab, n) > 0) L("grid: %d app%s", n, n == 1 ? "" : "s");
    return;
request_box: {
        if (rdw(AREQ) != 9 || rdw(WREQ) || rdw(TREQ)) { g_gstate = 9; g_gfail = t; L("grid: busy between item and box"); return; }
        uint64_t init[4] = {0, 0, 0, 0}, ty = g_gbty;
        g_gsavety = rq(ATYPE); g_gbusy = 1;
        if (w64(HSLOT3 + 8, 0) || dw(ATYPE, &ty, 8) || dw(AINIT, init, sizeof init) || w32(AZERO, 0x10) || w32(ANAME, 0) || w32(ASEL, 3)) {
            w64(ATYPE, g_gsavety); g_gbusy = 0; g_gstate = 9; g_gfail = t; return; }
        w32(AREQ, 1); g_gstate = 2; g_gt = t;
    }
}

// ---- walker ring: hint-widget class + app list ----
static void wk_poll(uint32_t *seen) {
    uint32_t wi = rdw(WIDX); if (wi - *seen > 16) *seen = wi - 16;
    for (; *seen != wi; (*seen)++) {
        uint64_t e[4]; if (dr(WENT + (*seen & 15) * 32, e, 32)) continue;
        uint32_t h = (uint32_t)e[2];
        if ((h == HINT_SUB_RAW || h == HINT_HDR_RAW) && heap(e[0]) && e[3] < 0x100) {
            uint64_t ty = rq(e[0]); if (ty >> 40 == 0x8 && ty != g_htype) { g_htype = ty; L("hint-widget class %lx", (unsigned long)ty); } }
        if (h == APP_LIST) grid_seen(e[0], e[3]);
    }
}

// ---- apps over UDP ----
static uint32_t compat_picture_acks(const struct app *a) {
    uint32_t pics = (uint32_t)((1ull << a->nwant) - 1);
    for (int i = 0; i < a->npics; i++) if (!a->pic[i].done) pics &= ~(1u << i);
    return pics;
}
static int compat_frame_slot(const struct app *a, unsigned i);
static void reply(struct app *a, const struct sockaddr_in *to, int type, const char *slug, uint32_t token) {
    struct ph_ack m; memset(&m, 0, sizeof m);
    m.h.type = type; m.h.ver = PH_VER; m.h.len = sizeof m; m.h.token = token; strncpy(m.h.slug, slug, sizeof m.h.slug - 1);
    if (a) {
        m.app_id = a->id;
        m.have_screen = a->ready;
        if (FB_COMPAT_PHONE_ICONS) {
            // Wait for each admitted static upload; acknowledge suppressed slots
            // so older clients do not repeatedly resend their other pictures.
            m.pics = compat_picture_acks(a);
            if (compat_frame_slot(a, 0)) {
                m.open |= PH_CAP_DIGAMMA_VIDEO | PH_CAP_DIGAMMA_PAD;
                if (a->smooth_video) m.open |= PH_CAP_DIGAMMA_SMOOTH;
                if (a->deadline_video) m.open |= PH_CAP_DIGAMMA_DEADLINE;
            }
        } else {
            for (int i = 0; i < a->npics; i++) if (a->pic[i].done) m.pics |= 1u << i;
        }
        m.live = live() && gobj_of(a->id) != NULL;
        m.focused = g_focus == 1 && g_active == (int)(a - A);
    }
    sendto(g_sock, &m, sizeof m, 0, (const struct sockaddr *)to, sizeof *to);
}
// ---- pictures: an app's images painted into borrowed game textures (phonekit/picture.py) ----
// Texture of a key (the UI's lookup, VI-Patch notes, game 0x2917FA0): bucket [0xE779C10 + (key & 0xFFF) * 8], count u16
// [0xE777C00 + (key & 0xFFF) * 2], u64 entries whose low 41 bits == key >> 23; object = [[0xE776C00 + page * 8]] + off
// (page = bits 41..48, off = bits 49..63 * 8); slot = [0xEB6F230] + (u16 [object + 6] << 4), +0 = the texture.
// Texture (vtable 0xA798C50): +0x18 pixel memory, +0x30 -> {5, key}, +0x38 u16 w, h, +0x3F format.
#define TX_BUCKETS 0xE779C10ull
#define TX_COUNTS  0xE777C00ull
#define TX_PAGES   0xE776C00ull
#define TX_SLOTS   0xEB6F230ull
#define TX_VT      0xA798C50ull
static int txp(uint64_t p) { return (p >= 0x1000000000ull && p < 0x2000000000ull) || heap(p); }   // texture-side heap pointers
static int tex_check(uint64_t tex, const struct pic *p, uint64_t *mem) {   // the texture of p's key, its size and format?
    uint8_t h[0x40]; uint64_t kp, k = 0;
    if (!txp(tex) || dr(tex, h, sizeof h) || *(uint64_t *)h != TX_VT) return 0;
    memcpy(&kp, h + 0x30, 8); if (!txp(kp) || dr(kp + 8, &k, 8) || k != p->key) return 0;
    uint16_t w, hh; memcpy(&w, h + 0x38, 2); memcpy(&hh, h + 0x3a, 2);
    if (w != p->w || hh != p->h || h[0x3f] != p->fmt) return 0;
    memcpy(mem, h + 0x18, 8); return *mem >= 0x10000000000ull;
}
static uint64_t tex_find(const struct pic *p) {
    uint32_t lo = (uint32_t)(p->key & 0xFFF); uint64_t bucket = rq(TX_BUCKETS + lo * 8ull), ent = 0, mem; uint16_t n = 0; dr(TX_COUNTS + lo * 2ull, &n, 2);
    for (int i = 0; txp(bucket) && i < n && i < 512; i++) { uint64_t e = rq(bucket + i * 8ull); if ((e & ((1ull << 41) - 1)) == (p->key >> 23)) { ent = e; break; } }
    if (!ent) return 0;
    uint64_t pg = rq(TX_PAGES + ((ent >> 41) & 0xFF) * 8), o = txp(pg) ? rq(pg) + (ent >> 49) * 8 : 0; uint16_t idx = 0;
    if (!txp(o) || dr(o + 6, &idx, 2)) return 0;
    uint64_t sl = rq(TX_SLOTS), tex = txp(sl) ? rq(sl + ((uint64_t)idx << 4)) : 0;
    return tex_check(tex, p, &mem) ? tex : 0;
}
// diagnostics: which candidate textures (texprobe.h) the game has loaded, at what size and format (once a session)
#include "texprobe.h"
static void tex_probe(void) {
    static int done_pid = -1; if (done_pid == g_pid) return; done_pid = g_pid;
    for (size_t i = 0; i < sizeof TEXPROBE / sizeof TEXPROBE[0]; i++) {
        struct pic p; memset(&p, 0, sizeof p); p.key = TEXPROBE[i].key;
        uint32_t lo = (uint32_t)(p.key & 0xFFF); uint64_t bucket = rq(TX_BUCKETS + lo * 8ull), ent = 0; uint16_t n = 0; dr(TX_COUNTS + lo * 2ull, &n, 2);
        for (int j = 0; txp(bucket) && j < n && j < 512; j++) { uint64_t e = rq(bucket + j * 8ull); if ((e & ((1ull << 41) - 1)) == (p.key >> 23)) { ent = e; break; } }
        uint64_t pg = ent ? rq(TX_PAGES + ((ent >> 41) & 0xFF) * 8) : 0, o = txp(pg) ? rq(pg) + (ent >> 49) * 8 : 0; uint16_t idx = 0;
        uint64_t sl = rq(TX_SLOTS), tex = txp(o) && !dr(o + 6, &idx, 2) && txp(sl) ? rq(sl + ((uint64_t)idx << 4)) : 0;
        uint8_t h[0x40];
        if (!ent) L("texprobe %s: no entry", TEXPROBE[i].name);
        else if (!txp(tex) || dr(tex, h, sizeof h) || *(uint64_t *)h != TX_VT) L("texprobe %s: entry, not loaded", TEXPROBE[i].name);
        else L("texprobe %s: %ux%u format %#x", TEXPROBE[i].name, *(uint16_t *)(h + 0x38), *(uint16_t *)(h + 0x3a), h[0x3f]);
    }
}
// textures every app paints with the same image (phonekit picture.SHARED: the credits' logos): several apps may hold one
static const uint64_t SHARED_KEYS[] = {0x198f742788730ae4ull /* vehicle_searchlight */, 0x015fbb6bae354b16ull /* vehicle_suspension_off */,
    0xc1214258f5801270ull /* vehicle_anchor */, 0x987d1b09192fc583ull /* vehicle_anchor_off */, 0x4790a0ee9d37062eull /* vehicle_suspension */,
    0xc2c36771d08d6e80ull /* vehicle_searchlight_off: look's back chevron */};
static int pic_shared(uint64_t key) { for (size_t i = 0; i < sizeof SHARED_KEYS / sizeof *SHARED_KEYS; i++) if (SHARED_KEYS[i] == key) return 1; return 0; }
static struct pic *pic_other(uint64_t key, const struct app *except) {   // another app's picture in this texture
    for (int k = 0; k < PH_MAXAPPS; k++) if (A[k].used && &A[k] != except) for (int i = 0; i < A[k].npics; i++) if (A[k].pic[i].key == key) return &A[k].pic[i];
    return NULL;
}
static int pic_owner(uint64_t key, const struct app *except) {   // another app already paints this texture?
    if (pic_shared(key)) return 0;
    for (int k = 0; k < PH_MAXAPPS; k++) if (A[k].used && &A[k] != except) for (int i = 0; i < A[k].npics; i++) if (A[k].pic[i].key == key) return 1;
    return 0;
}
static int tex_taken(uint64_t tex, const struct pic *self) {   // painted (or claimed) by another picture?
    for (int k = 0; k < PH_MAXAPPS; k++) for (int i = 0; A[k].used && i < A[k].npics; i++) { const struct pic *q = &A[k].pic[i]; if (q != self && q->tex == tex && q->mem) return 1; }
    return 0;
}
#define DIGAMMA_FRAME_KEY UINT64_C(0x10a999ef905e45be) // phonekit.picture.key("audio_mix_haitian")
static int compat_icon(const char *slug, const struct ph_reg *r) {
    if (!r->npics || r->pic_w[0] != 256 || r->pic_h[0] != 256 ||
        r->pic_fmt[0] != 0x62 || r->pic_size[0] != 65536) return 0;
    if (!strcmp(slug, "fruitbasket")) return r->pic_key[0] == 0x4565e7460cd71e92ull;
    if (!strcmp(slug, "digamma")) return r->npics == 1 && r->pic_key[0] == DIGAMMA_FRAME_KEY;
    if (strcmp(slug, "fruityfish") || r->pic_key[0] != 0xec7a0bb0715e66c6ull) return 0;
    // phonekit.picture.key('vehicle_underglow_off'), an existing 128px BC7 pool entry.
    return r->npics > 1 && r->pic_key[1] == 0x256f03666f21b940ull &&
           r->pic_w[1] == 128 && r->pic_h[1] == 128 &&
           r->pic_fmt[1] == 0x62 && r->pic_size[1] == 16384 ? 2 : 1;
}
static int compat_frame_slot(const struct app *a, unsigned i) {
    return i == 0 && a->npics == 1 && !strcmp(a->slug, "digamma") &&
           a->pic[0].key == DIGAMMA_FRAME_KEY && a->pic[0].size == 65536;
}
static int compat_frame_visible(const struct app *a) {
    return live() && g_inapp && g_vpage == 1 && g_active >= 0 && a == &A[g_active];
}
static int compat_frame_bc7(const uint8_t *pixels, size_t size) {
    for (size_t i = 0; i < size; i += 16)
        if ((pixels[i] & 0x7f) != 0x40) return 0;
    return 1;
}
static void compat_pics_reset(struct app *a) {
    for (int i = 0; i < a->npics; i++) {
        struct pic *p = &a->pic[i];
        free(p->orig); free(p->stage); free(p->painted);
        p->orig = p->stage = p->painted = NULL;
        p->tex = p->mem = 0;
        p->ngot = 0; p->done = p->gen = p->clash = p->frame_pending = p->showing_frame = 0;
        p->frames_received = p->frames_replaced = p->frames_incomplete = 0;
        if (p->got) memset(p->got, 0, (p->size + PH_CHUNK - 1) / PH_CHUNK);
        if (p->data) memset(p->data, 0, p->size);
    }
}
static int compat_icon_write(const struct pic *p, uint64_t mem, const uint8_t *image, const uint8_t *expected) {
    uint8_t check[4096];
    if (!fb_copy_range_ok(mem, (uintptr_t)image, p->size)) return -1;
    for (size_t pos = 0; pos < p->size;) {
        size_t n = fb_copy_piece(mem + pos, (uintptr_t)(image + pos), p->size - pos);
        if (dr(mem + pos, check, n) || memcmp(check, expected + pos, n)) return -1;
        pos += n;
    }
    for (size_t pos = 0; pos < p->size;) {
        size_t n = fb_copy_piece(mem + pos, (uintptr_t)(image + pos), p->size - pos);
        if (memcmp(image + pos, expected + pos, n)) {
            uint64_t checked = 0;
            if (!tex_check(p->tex, p, &checked) || checked != mem ||
                dr(mem + pos, check, n) || memcmp(check, expected + pos, n) ||
                dw(mem + pos, image + pos, n)) return -1;
        }
        pos += n;
    }
    return 0;
}
static void compat_icon_paint(struct pic *p, uint64_t mem, const char *slug) {
    // A later change belongs to the game or another mod. Leave it in place.
    if (p->mem) return;
    p->orig = malloc(p->size);
    uint64_t checked = 0;
    if (!p->orig || dr(mem, p->orig, p->size) ||
        !tex_check(p->tex, p, &checked) || checked != mem) {
        free(p->orig);
        p->orig = NULL;
        return;
    }
    p->mem = mem;
    if (!memcmp(p->orig, p->data, p->size)) {
        free(p->orig);
        p->orig = NULL;
        return;
    }
    int result = compat_icon_write(p, mem, p->data, p->orig);
    if (result) { free(p->orig); p->orig = NULL; }
    L("compatibility icon: %s (rc %d)", slug, result);
}
static void compat_icon_release(const struct pic *p, uint64_t mem) {
    compat_icon_write(p, mem, p->orig, p->data);
}
static void compat_frame_release(struct pic *p) {
    if (p->mem && p->orig && p->painted && p->tex && !p->clash) {
        uint64_t mem = 0;
        if (g_pid < 0 || tex_find(p) != p->tex || !tex_check(p->tex, p, &mem) || mem != p->mem ||
            compat_icon_write(p, mem, p->orig, p->painted)) p->clash = 1;
    }
    free(p->orig); free(p->painted);
    p->orig = p->painted = NULL;
    p->tex = p->mem = 0;
    p->frame_pending = p->showing_frame = 0;
}
static int compat_frame_tick(struct app *a, struct pic *p) {
    const int visible = compat_frame_visible(a);
    if (!visible) {
        p->frame_pending = 0;
        if (!p->icon) {
            compat_frame_release(p);
            return 0;
        }
        if (!p->done || (p->mem && !p->showing_frame)) return 0;
    } else if (!p->frame_pending) {
        return 0;
    }
    if (p->clash) return 0;
    const uint8_t *image = visible ? p->data : p->icon;
    uint64_t tex = tex_find(p), mem = 0;
    if (!tex || !tex_check(tex, p, &mem) || tex_taken(tex, p)) return 0;
    if (p->mem && (p->mem != mem || p->tex != tex)) {
        p->clash = 1;
        return 0;
    }
    if (!p->mem) {
        p->orig = malloc(p->size);
        p->painted = malloc(p->size);
        if (!p->orig || !p->painted || dr(mem, p->orig, p->size)) {
            compat_frame_release(p);
            return 0;
        }
        memcpy(p->painted, p->orig, p->size);
        p->tex = tex;
    }
    p->frame_pending = 0;
    if (tex_find(p) != tex || compat_icon_write(p, mem, image, p->painted)) {
        // An allocation or ownership change ends this lease. Leave those pixels alone.
        p->clash = 1;
        L("digamma: display update rejected by texture guard");
        return 0;
    }
    if (visible && !p->showing_frame) L("digamma: live display accepted");
    if (!visible && !p->mem) L("compatibility icon: digamma");
    p->mem = mem;
    p->showing_frame = visible;
    memcpy(p->painted, image, p->size);
    return visible;
}
static double next_digamma_paint;
static void digamma_video_tick(double t) {
    static double report_start, paint_total, paint_peak;
    static unsigned painted;
    for (int k = 0; k < PH_MAXAPPS; k++) {
        struct app *a = &A[k];
        if (!a->used || !compat_frame_slot(a, 0)) continue;
        struct pic *p = &a->pic[0];
        if (!compat_frame_visible(a)) {
            p->frame_pending = 0;
            if (!p->icon || p->showing_frame) compat_frame_tick(a, p);
            next_digamma_paint = report_start = paint_total = paint_peak = 0;
            painted = p->frames_received = p->frames_replaced = p->frames_incomplete = 0;
            continue;
        }
        if (!report_start) report_start = t;
        double interval = a->smooth_video ? FB_DIGAMMA_SMOOTH_SECONDS : FB_DIGAMMA_FRAME_SECONDS;
        if (a->deadline_video) interval = FB_DIGAMMA_NATIVE_MIN_SECONDS;
        if (p->frame_pending && !p->clash && fb_frame_due(t, &next_digamma_paint, interval)) {
            double start = video_now();
            if (compat_frame_tick(a, p)) {
                double duration = video_now() - start;
                paint_total += duration;
                if (duration > paint_peak) paint_peak = duration;
                painted++;
            }
        }
        if (t - report_start >= 5) {
            if (p->frames_received || p->frames_incomplete) L("digamma: wrote %u frames in %.1f s (%u received, %u superseded, %u incomplete, paint %.2f ms avg / %.2f ms peak)",
                                      painted, t - report_start, p->frames_received, p->frames_replaced,
                                      p->frames_incomplete,
                                      painted ? 1000 * paint_total / painted : 0.0, 1000 * paint_peak);
            report_start = t;
            painted = p->frames_received = p->frames_replaced = p->frames_incomplete = 0;
            paint_total = paint_peak = 0;
        }
    }
}
static void pics_tick(double t) {          // every 0.5 s: find each finished picture's texture, paint it, keep it painted
    static double tl; if (t - tl < 0.5 || g_pid < 0) return; tl = t;
    if (FB_COMPAT_PHONE_ICONS && !live()) return;
    if (!FB_COMPAT_PHONE_ICONS) { static double t0; if (!t0) t0 = t; if (t - t0 > 20 && live()) tex_probe(); }
    for (int k = 0; k < PH_MAXAPPS; k++) for (int i = 0; A[k].used && i < A[k].npics; i++) {
        struct pic *p = &A[k].pic[i]; uint64_t mem = 0;
        if (FB_COMPAT_PHONE_ICONS && compat_frame_slot(&A[k], i)) {
            if (!compat_frame_visible(&A[k])) compat_frame_tick(&A[k], p);
            continue;
        }
        if (!p->done || (FB_COMPAT_PHONE_ICONS && p->mem)) continue;
        if (!p->tex || !tex_check(p->tex, p, &mem)) { p->tex = tex_find(p); if (!p->tex || !tex_check(p->tex, p, &mem)) { p->tex = 0; continue; } }
        if (!pic_shared(p->key) && tex_taken(p->tex, p)) {   // another name resolving to a texture an app already paints (the game's fallback for a missing one)
            if (!p->clash) { p->clash = 1; L("picture %d of %s: texture %lx (key %016lx) already painted by another picture: skipped", i, A[k].slug, (unsigned long)p->tex, (unsigned long)p->key); }
            p->tex = 0; continue; }
        if (FB_COMPAT_PHONE_ICONS) { compat_icon_paint(p, mem, A[k].slug); continue; }
        if (mem != p->mem) {                // new (or the game reloaded it): keep the original pixels, then ours
            uint8_t first[16];
            if (dr(mem, first, 16)) continue;
            if (memcmp(first, p->data, 16)) { if (!p->orig) p->orig = malloc(p->size); if (p->orig && dr(mem, p->orig, p->size)) { free(p->orig); p->orig = NULL; } }
            if (!tex_check(p->tex, p, &mem)) continue;   // re-validated right before the write
            int rc = dw(mem, p->data, p->size); p->mem = mem;
            L("picture %d of %s -> texture %lx (%ux%u) pixels %lx: rc %d", i, A[k].slug, (unsigned long)p->tex, p->w, p->h, (unsigned long)mem, rc);
            continue;
        }
        uint8_t a[16], b[16]; uint32_t mid = p->size / 2 & ~15u;
        if (dr(mem, a, 16) || dr(mem + mid, b, 16)) continue;
        if ((memcmp(a, p->data, 16) || memcmp(b, p->data + mid, 16)) && tex_check(p->tex, p, &mem) && mem == p->mem)
            L("picture %d of %s painted again (rc %d)", i, A[k].slug, dw(mem, p->data, p->size));
    }
}
static void pics_release(struct app *a) {  // the textures' own pixels back
    for (int i = 0; i < a->npics; i++) { struct pic *p = &a->pic[i]; uint64_t mem;
        if (FB_COMPAT_PHONE_ICONS && compat_frame_slot(a, i)) {
            compat_frame_release(p);
            free(p->data); free(p->got); free(p->stage); free(p->icon);
            continue;
        }
        struct pic *o = pic_shared(p->key) ? pic_other(p->key, a) : NULL;
        if (o) { if (!o->orig) { o->orig = p->orig; p->orig = NULL; } free(p->data); free(p->got); free(p->orig); free(p->stage); continue; }   // still shown by another app
        if (g_pid > 0 && p->orig && p->tex && tex_check(p->tex, p, &mem) && mem == p->mem) {
            if (FB_COMPAT_PHONE_ICONS) compat_icon_release(p, mem);
            else L("picture %d of %s: texture restored (rc %d)", i, a->slug, dw(mem, p->orig, p->size));
        }
        free(p->data); free(p->got); free(p->orig); free(p->stage); }
    a->npics = 0;
}
static void launch_note(const char *slug, int stopped);
// the app on screen restarted (e.g. FruitBasket reinstalling itself): its old screen stays shown, so when it is back it
// is the active app again (else page changes and Circle went nowhere and the phone was stuck on that page)
static char g_was[24]; static double g_wast;
static void vpage_force(void);
static void app_drop(int k, const char *why) {
    struct app *a = &A[k]; if (!a->used) return;
    char a_slug[24]; memcpy(a_slug, a->slug, sizeof a_slug);
    L("app %s removed (%s)", a->slug, why); launch_note(a->slug, !strcmp(why, "stopped"));
    pics_release(a);
    free(a->screen); free(a->own); free(a->got); memset(a, 0, sizeof *a);
    if (g_active == k) { g_active = -1; g_focus = 0; set_int(3, 0); memcpy(g_was, a_slug, sizeof g_was); g_wast = phone_now(); }
    if (g_tab3 >= 0 && g_tab3 / 16 == k) screen_switch(-1);
    g_gdirty = 1; card_update();
}
static struct app *app_find(const char *slug) { for (int k = 0; k < PH_MAXAPPS; k++) if (A[k].used && !strncmp(A[k].slug, slug, 24)) return &A[k]; return NULL; }
static void net_poll(double t) {
    union { struct ph_hdr h; struct ph_reg r; struct ph_scr s; struct ph_pic p; struct ph_int i; struct ph_text x; uint8_t b[sizeof(struct ph_pic) + 64]; } m;
    struct sockaddr_in from; socklen_t fl;
    for (int guard = 0; guard < 64; guard++) {
        fl = sizeof from; ssize_t n = recvfrom(g_sock, &m, sizeof m, MSG_DONTWAIT, (struct sockaddr *)&from, &fl);
        if (n < (ssize_t)sizeof(struct ph_hdr) || m.h.ver != PH_VER) return;
        m.h.slug[sizeof m.h.slug - 1] = 0;
        struct app *a = app_find(m.h.slug);
        if (m.h.type == PH_REG && n >= (ssize_t)sizeof(struct ph_reg)) {
            if (a && a->token == m.h.token) { a->heard = t; a->addr = from; reply(a, &from, PH_ACK, a->slug, a->token); continue; }
            if (a) app_drop((int)(a - A), "re-registered");
            int k = 0; while (k < PH_MAXAPPS && A[k].used) k++;
            if (k == PH_MAXAPPS || !m.r.screen_size || m.r.screen_size > 512 * 1024 || m.r.nev > PH_MAXEV || m.r.glyph >= NGLYPHS) { L("app %s refused", m.h.slug); continue; }
            a = &A[k]; memset(a, 0, sizeof *a);
            a->used = 1; strncpy(a->slug, m.h.slug, sizeof a->slug - 1); memcpy(a->name, m.r.name, sizeof a->name); a->name[sizeof a->name - 1] = 0;
            a->token = m.h.token; a->addr = from; a->heard = t; a->glyph = m.r.glyph; a->nev = m.r.nev; a->card = m.r.card; a->card_art = m.r.card_art <= NGLYPHS ? m.r.card_art : 0; a->build = m.r.build; memcpy(a->ev, m.r.ev, sizeof a->ev);
            a->id = 0x1000 + (uint32_t)a->glyph * 0x40 + (uint32_t)k;   // the framework tile shows glyph (id - 0x1000) / 0x40
            a->npages = m.r.npages >= 1 && m.r.npages <= PH_MAXPAGES ? m.r.npages : 1; a->single = m.r.flags & PH_REG_SINGLE; a->tabs = a->single ? m.r.tabs : m.r.tabs <= a->npages ? m.r.tabs : 0; { uint32_t o = 0;
                for (int i = 0; i < a->npages; i++) { a->poff[i] = o; a->psz[i] = a->npages == 1 ? m.r.screen_size : m.r.page_size[i]; o += a->psz[i]; }
                if (o != m.r.screen_size) { L("app %s refused (page sizes)", m.h.slug); memset(a, 0, sizeof *a); continue; } }
            a->ssize = m.r.screen_size; a->screen = malloc(a->ssize); a->got = calloc((a->ssize + PH_CHUNK - 1) / PH_CHUNK, 1);
            if (!a->screen || !a->got) { app_drop(k, "out of memory"); continue; }
            for (int i = 0; i < m.r.npics && i < PH_MAXPICS; i++) a->want[i] = m.r.pic_key[i];
            a->nwant = m.r.npics < PH_MAXPICS ? m.r.npics : PH_MAXPICS;
            int picture_count = FB_COMPAT_PHONE_ICONS ? compat_icon(a->slug, &m.r) : a->nwant;
            for (int i = 0; i < picture_count; i++) {
                struct pic *p = &a->pic[a->npics];
                if (!m.r.pic_size[i] || m.r.pic_size[i] > PH_PICMAX || pic_owner(m.r.pic_key[i], a)) { L("app %s: picture %d refused (size %u or texture taken)", a->slug, i, m.r.pic_size[i]); break; }
                p->key = m.r.pic_key[i]; p->size = m.r.pic_size[i]; p->w = m.r.pic_w[i]; p->h = m.r.pic_h[i]; p->fmt = m.r.pic_fmt[i];
                p->data = malloc(p->size); p->got = calloc((p->size + PH_CHUNK - 1) / PH_CHUNK, 1);
                if (!p->data || !p->got) { free(p->data); free(p->got); memset(p, 0, sizeof *p); break; }
                a->npics++;
                if (FB_COMPAT_PHONE_ICONS && (m.r.flags & PH_REG_DIGAMMA_ICON) && compat_frame_slot(a, i))
                    p->icon = malloc(p->size);
            }
            a->smooth_video = FB_COMPAT_PHONE_ICONS && a->single && compat_frame_slot(a, 0) &&
                              (m.r.flags & PH_REG_DIGAMMA_SMOOTH);
            a->deadline_video = a->smooth_video && (m.r.flags & PH_REG_DIGAMMA_DEADLINE);
            L("app %s (%s) registered: id %x, glyph %u, %u events, screen %u bytes, %d pictures", a->slug, a->name, a->id, a->glyph, a->nev, a->ssize, a->npics);
            reply(a, &from, PH_ACK, a->slug, a->token); continue;
        }
        if (!a || a->token != m.h.token) { if (m.h.type != PH_BYE) reply(NULL, &from, PH_RESET, m.h.slug, m.h.token); continue; }
        a->heard = t; a->addr = from;
        switch (m.h.type) {
        case PH_SCR:
            if (!a->ready && m.s.off % PH_CHUNK == 0 && m.s.n <= PH_CHUNK && m.s.off + m.s.n <= a->ssize && n >= (ssize_t)(offsetof(struct ph_scr, data) + m.s.n)) {
                memcpy(a->screen + m.s.off, m.s.data, m.s.n);
                if (!a->got[m.s.off / PH_CHUNK]) { a->got[m.s.off / PH_CHUNK] = 1; a->sgot += m.s.n; }
                if (a->sgot == a->ssize) { a->ready = 1; g_gdirty = 1; L("app %s ready (screen complete)", a->slug); card_update();
                    if (g_active < 0 && g_was[0] && !strncmp(g_was, a->slug, 24) && phone_now() - g_wast < 60) {
                        g_was[0] = 0; int pg = g_vpage; set_active((int)(a - A)); g_vpage = pg; vpage_force(); L("app %s: back, still on screen (page %d)", a->slug, pg); } }
            }
            break;
        case PH_INT: if (m.i.i == PH_I_CARD_HOTKEY) { if (a->card_hotkey != (m.i.v != 0)) L("app %s: Triangle %s", a->slug, m.i.v ? "opens it" : "off");   // (resent with every registration)
                                             a->card_hotkey = m.i.v != 0; card_update(); }
            else if (m.i.i == PH_I_CARD_SHOW) { if (a->card_off != !m.i.v) L("app %s: card %s", a->slug, m.i.v ? "shown" : "hidden");
                                             a->card_off = !m.i.v; card_update(); }
            else if (m.i.i < PH_INTS) { a->iv[m.i.i] = m.i.v; if (g_active == (int)(a - A) && !(a->single && ISLOT(m.i.i) == 9)) set_int(ISLOT(m.i.i), m.i.v); if (g_card == (int)(a - A)) card_update(); } break;
        case PH_TEXT: if (m.x.i < PH_TEXTS) { m.x.s[PH_TEXTLEN - 1] = 0; memcpy(a->tv[m.x.i], m.x.s, PH_TEXTLEN); if (g_active == (int)(a - A)) set_text(TSLOT(m.x.i), m.x.s);
                if (g_card == (int)(a - A)) card_update(); } break;
        case PH_PIC: if (n >= (ssize_t)offsetof(struct ph_pic, data) && m.p.idx < a->npics) {
                int frame = FB_COMPAT_PHONE_ICONS && compat_frame_slot(a, m.p.idx);
                if (FB_COMPAT_PHONE_ICONS && m.p.gen != 0 && (!frame || !compat_frame_visible(a))) break;
                struct pic *p = &a->pic[m.p.idx]; uint32_t nch = (p->size + PH_CHUNK - 1) / PH_CHUNK;
                if (frame && p->icon && !p->done && m.p.gen != 0) break;
                if (frame && ((m.p.gen == 0 && p->done) ||
                    (m.p.gen && m.p.gen != p->gen && !fb_frame_newer(m.p.gen, p->gen)))) break;
                if (m.p.off >= p->size || m.p.off % PH_CHUNK) break;
                size_t left = p->size - m.p.off;
                if (m.p.n != (left < PH_CHUNK ? left : PH_CHUNK) ||
                    n < (ssize_t)(offsetof(struct ph_pic, data) + m.p.n)) break;
                if (m.p.gen != p->gen) {    // new pixels (phone_picture): into a staging copy, the old ones stay painted meanwhile
                    if (frame && p->gen && p->ngot && p->ngot < nch) p->frames_incomplete++;
                    p->gen = m.p.gen; memset(p->got, 0, nch); p->ngot = 0;
                    if (p->done && !p->stage) p->stage = malloc(p->size);
                }
                uint8_t *dst = p->done ? p->stage : p->data;
                if (dst && p->ngot < nch) {
                    memcpy(dst + m.p.off, m.p.data, m.p.n);
                    if (!p->got[m.p.off / PH_CHUNK]) { p->got[m.p.off / PH_CHUNK] = 1; p->ngot++; }
                    if (p->ngot == nch) {
                        int valid = !frame || compat_frame_bc7(dst, p->size);
                        if (valid && !p->done) {
                            if (frame && p->icon) memcpy(p->icon, dst, p->size);
                            p->done = 1;
                            L("app %s: picture %d complete (%u bytes)", a->slug, m.p.idx, p->size);
                        } else if (valid) {
                            if (frame) {
                                uint8_t *previous = p->data;
                                p->data = p->stage;
                                p->stage = previous;
                            } else {
                                memcpy(p->data, p->stage, p->size);
                                p->mem = 0;
                            }
                        }
                        if (valid && frame && m.p.gen != 0) {
                            p->frames_received++;
                            p->frames_replaced += p->frame_pending != 0;
                            p->frame_pending = 1;
                        }
                        if (!frame) { free(p->stage); p->stage = NULL; }
                    }
                } } break;
        case PH_PING: reply(a, &from, PH_ACK, a->slug, a->token); break;
        case PH_BYE: app_drop((int)(a - A), "stopped"); break;
        }
    }
}
static void apps_timeout(double t) {
    for (int k = 0; k < PH_MAXAPPS; k++) if (A[k].used && t - A[k].heard > PH_TIMEOUT) app_drop(k, "no heartbeat");
    if (FB_COMPAT_PHONE_ICONS) return;
    // an app whose pictures were refused (another app held the textures, e.g. an older build of that app): once they
    // are free, it registers again and gets them (else it showed the other app's images until it restarted)
    for (int k = 0; k < PH_MAXAPPS; k++) {
        struct app *a = &A[k]; if (!a->used || !a->ready || a->npics >= a->nwant || t - a->tfree < 5) continue;
        a->tfree = t; int free_ = 1;
        for (int i = a->npics; i < a->nwant; i++) if (pic_owner(a->want[i], a)) { free_ = 0; break; }
        if (!free_) continue;
        char slug[24]; memcpy(slug, a->slug, sizeof slug); struct sockaddr_in to = a->addr; uint32_t tok = a->token;
        L("app %s: its pictures' textures are free: registering it again", slug);
        app_drop(k, "pictures free"); reply(NULL, &to, PH_RESET, slug, tok);
    }
}
static void send_event(struct app *a, int ev) {
    struct ph_event m; memset(&m, 0, sizeof m);
    m.h.type = PH_EVENT; m.h.ver = PH_VER; m.h.len = sizeof m; m.h.token = a->token; strncpy(m.h.slug, a->slug, sizeof m.h.slug - 1); m.ev = (uint8_t)ev;
    sendto(g_sock, &m, sizeof m, 0, (const struct sockaddr *)&a->addr, sizeof a->addr);
}
// Grid focus while an app is open: leaving a screen for a page (Cross on a tab) gives the home grid its focus back for
// a moment, and it re-posts the focus of the icon it last had (e.g. Frame Gen after Jellyfin FM was opened with
// Triangle): taken as is, that made Frame Gen the active app and the next load showed its screen. So a grid focus
// that comes while an app is open waits (g_held): a screen or page load within HOLD_S drops it (it was that bounce);
// else it is the real home screen (the app was left) and applies.
#define HOLD_S 0.8
// On the home grid a focus applies at once: holding it (it once filtered a stray re-post after Cross) opened the app
// focused before when Cross came within the hold (seen: Jellyfin FM left, ps5-mvfg focused, Cross 350 ms later).
static int g_held, g_onpage; static uint32_t g_hold4[4]; static double g_holdt, g_holdfor;

static void digamma_pad_reply(const struct app *a, int active, uint16_t held) {
    static uint32_t sequence;
    struct ph_pad m = {0};
    m.h.type = PH_PAD;
    m.h.ver = PH_VER;
    m.h.len = sizeof m;
    m.h.token = a->token;
    memcpy(m.h.slug, a->slug, sizeof m.h.slug);
    m.sequence = ++sequence;
    m.active = !!active;
    m.held = active ? (uint8_t)held : 0;
    m.held_hi = active ? (uint8_t)(held >> 8) : 0;
    sendto(g_sock, &m, sizeof m, 0, (const struct sockaddr *)&a->addr, sizeof a->addr);
}

static void digamma_pad_tick(void) {
    static int previous = -1, armed;
    static uint32_t token;
    int index = -1;
    if (!g_held && g_active >= 0 && g_active < PH_MAXAPPS &&
        compat_frame_slot(&A[g_active], 0) && A[g_active].single &&
        !A[g_active].stale && compat_frame_visible(&A[g_active]))
        index = g_active;

    if (index != previous || (index >= 0 && token != A[index].token)) {
        if (previous >= 0 && A[previous].used && A[previous].token == token)
            digamma_pad_reply(&A[previous], 0, 0);
        previous = index;
        token = index >= 0 ? A[index].token : 0;
        armed = 0;
    }
    if (index < 0) return;

    // PPSA38500 01.002.001: FruityFish's verified pad-0 held word.
    // Observe it only after this session's build checks and phone hooks succeed.
    uint32_t encoded = 0;
    if (dr(UINT64_C(0xE463660), &encoded, sizeof encoded)) {
        digamma_pad_reply(&A[index], 0, 0);
        armed = 0;
        return;
    }
    uint16_t held = fb_digamma_buttons(encoded);
    // Cross that opened Play is still held. Start after the opening press is released.
    if (!held) armed = 1;
    digamma_pad_reply(&A[index], 1, armed ? held : 0);
}
static int digamma_smooth_play(void) {
    if (g_held || g_active < 0 || g_active >= PH_MAXAPPS) return 0;
    const struct app *a = &A[g_active];
    if (!a->used || !a->smooth_video || a->stale || !compat_frame_visible(a)) return 0;
    return a->deadline_video ? 2 : 1;
}

static void digamma_video_wait(double full_tick) {
    const struct pic *pic = &A[g_active].pic[0];
    double now = video_now();
    int wait = fb_wait_us(full_tick + .020 - now, FB_DIGAMMA_POLL_US);
    if (pic->frame_pending && !pic->clash) wait = fb_wait_us(next_digamma_paint - now, wait);
    fd_set readable;
    FD_ZERO(&readable); FD_SET(g_sock, &readable);
    struct timeval timeout = {0, wait};
    select(g_sock + 1, &readable, NULL, NULL, &timeout);
}

static void digamma_service_video(double now, int deadline) {
    static double next_pad;
    const double period = FB_DIGAMMA_POLL_US / 1000000.0;
    if (!deadline || fb_frame_due(now, &next_pad, period)) digamma_pad_tick();
    digamma_video_tick(video_now());
}
static uint32_t g_lastgrid;   // the grid icon focused when the app was opened (a bounce re-posts it)
static double ms(void) { double t = phone_now(); return (t - (long)t) * 1000; }   // log: the millisecond   // g_onpage: page n >= 1 on screen
static void vpage_reset(void);
static void grid_focus(const uint32_t e4[4]) {   // home grid focus: one of ours? (the page goes back to 0 after each load)
    if (!g_alt) { g_alt = 1; L("launcher in: the page slot takes its table entry"); page_arm(-1, 0); }
    g_page = 0; g_inapp = 0; g_onpage = 0; g_lastgrid = e4[2];
    int k = -1; for (int i = 0; i < PH_MAXAPPS; i++) if (A[i].used && A[i].ready && A[i].id == e4[2]) k = i;
    if (e4[2] == CARD_FOCUS_HASH) L("card focused");
    if (k >= 0) g_focus = 1;            // a custom app: Cross opens it
    else if (g_card >= 0) { g_focus = 2; k = g_card; }   // a game app or the card: the card app is the one Triangle/Cross on the card opens
    else g_focus = 0;
    set_int(3, g_focus);
    if (k >= 0) { set_active(k); screen_switch(k); vpage_reset(); }
}
// single-screen apps (PH_REG_SINGLE): every page is a panel of the one screen, shown while int 8 (PhoneNav) is its
// index: a page change is a value write (no load, no flash). Cross on a page link posts PAGE_<n>, Circle on a page
// posts its parent's PAGE_<n> (page 0: the screen's own exit), L1 / R1 (the screen's tab control) the tab before / after.
#define TAB_R1 0x29eb385cu    // (seen twice in game: R1 -> 29eb385c)
#define TAB_L1 0xd4e9057du
#define FDELAY 0.05
static double g_ftime = -1; static int g_fphase;
static void vpage_set(int n, const char *why) {
    if (g_active < 0) return;
    if (n < A[g_active].tabs) g_vtab = n;
    set_int(8, n); g_ftime = phone_now() + FDELAY; g_fphase = 0;
    if (n != g_vpage) { g_vpage = n; L("page %d of %s (%s)", n, A[g_active].slug, why); send_event(&A[g_active], PH_EV_PAGE + n); }
}
// (written again even when our copy says 0: the field is the game's PhoneNav header value, which the game's own apps
// change behind us - Hello World opened with its pages hidden, the shared header and credits shown)
// The focus page (int 9, ui.FPAGE): written FDELAY after the page value, once the page is visible: a page's setFocus
// (ui.focus_on_enter) bound to the page value itself ran before its page was shown and took nothing (the tab bar did)
static void vpage_force(void) { g_iset[8] = 0; set_int(8, g_vpage); g_ftime = phone_now() + FDELAY; g_fphase = 0; }
#define FPAGE_NONE 127   // (ui.focus_on_enter: every setFocus's index past its children)
static void fpage_tick(double t) {   // two writes: FPAGE_NONE, then (once that one went out) the page
    if (g_ftime < 0 || t < g_ftime) return;
    if (g_active < 0 || !A[g_active].single) { g_ftime = -1; return; }
    if (!g_fphase) { set_int(9, FPAGE_NONE); g_fphase = 1; return; }
    if (!g_isent[9]) return;            // (FPAGE_NONE not written yet)
    g_ftime = -1; g_fphase = 0; set_int(9, g_vpage); L("focus page %d (%s)", g_vpage, A[g_active].slug);
}
static void vpage_reset(void) { g_vpage = g_vtab = 0; vpage_force(); }   // an app opens on page 0
static void focus_loaded(void) {   // a screen or page just loaded: we are in an app; a held grid focus was the bounce
    if (g_held) { g_held = 0; L("grid focus %08x during a page load (%.0f ms after it): ignored", g_hold4[2], (phone_now() - g_holdt) * 1000); }
    g_inapp = 1;
}
static void focus_tick(double t) {  // a held grid focus with no load after it: the home screen is really up
    if (g_held && t - g_holdt > g_holdfor) { g_held = 0; grid_focus(g_hold4); }
}
static void on_event(uint32_t e4[4]) {
    // ui.page_link: focusing a tab / About posts PAGE_<n>: the next load of the app screen (Cross follows the reload link)
    // shows page n
    for (int n = 0; n < NPAGES; n++) if (g_active >= 0 && (e4[1] == PAGE_HASH[n] || e4[2] == PAGE_HASH[n] || e4[3] == PAGE_HASH[n])) {
        if (g_held) { g_held = 0; L("grid focus %08x before a page focus: ignored", g_hold4[2]); }
        if (A[g_active].single) { g_inapp = 1; vpage_set(n, "Cross / Circle"); return; }
        // (Home / this page: L1 / R1's next page stays armed; a page posted by Cross (ui open_page: a details page) comes
        // again after a load re-armed L1 / R1's page, so that page is armed again)
        g_inapp = 1; if (g_page != n || (n > 0 && n != g_onpage && g_armed != n)) { g_page = n; page_arm(g_active, n > 0 && n != g_onpage ? n : tab_next(g_active, g_onpage)); } return; }
    if (g_active >= 0 && A[g_active].single && (e4[1] == PAGE_UP_HASH || e4[2] == PAGE_UP_HASH || e4[3] == PAGE_UP_HASH)) {
        g_inapp = 1; vpage_set(g_vtab, "Circle: its tab"); return; }
    if (g_active >= 0 && A[g_active].single && A[g_active].tabs && (e4[1] == TAB_L1 || e4[1] == TAB_R1)) {
        int t = A[g_active].tabs, c = g_vpage < t ? g_vpage : g_vtab;   // (a sub-page: from its last tab)
        g_inapp = 1; vpage_set(e4[1] == TAB_R1 ? (c + 1) % t : (c + t - 1) % t, e4[1] == TAB_R1 ? "R1" : "L1"); return; }
    // an app's own focus event (ui uiFocusedScriptEventBehavior, e.g. FruitBasket's rows) comes as EV_FOCUS too, its hash
    // where a grid focus has the app id: the active app's, not the grid's
    if (e4[1] == EV_FOCUS && g_active >= 0) for (int i = 0; i < A[g_active].nev; i++) if (e4[2] == A[g_active].ev[i]) {
        if (g_held) { g_held = 0; L("grid focus %08x before an app's focus event: ignored", g_hold4[2]); }
        g_inapp = 1; L("focus: %s event %d", A[g_active].slug, i); send_event(&A[g_active], i); return; }
    if (e4[1] == EV_FOCUS) {
        // back to page 0 from page n (Home / the first tab): main is kept loaded, so no load follows that bounce
        if (g_inapp && g_onpage > 0 && g_page == 0) { g_onpage = 0; L("grid focus %08x: back to page 0, ignored", e4[2]);
            if (g_active >= 0) send_event(&A[g_active], PH_EV_PAGE); return; }
        // in an app, only a re-post of the icon the app was opened from can be a bounce; any other icon is the user on the
        // home grid (the app was left: no event says so), applied as on the home grid
        if (g_inapp && e4[2] != g_lastgrid) { g_inapp = 0; g_onpage = 0; L("grid focus %08x: the app was left", e4[2]); if (g_armed > 0) page_arm(-1, 0); }
        L("grid focus %08x at .%03.0f%s", e4[2], ms(), g_inapp ? " (in an app)" : "");
        if (g_held && !g_inapp) L("grid focus %08x replaced before it applied", g_hold4[2]);
        // on the home grid: at once (Cross can follow the focus within 100 ms; a held focus opened the app focused before)
        if (!g_inapp) { g_held = 0; grid_focus(e4); return; }
        memcpy(g_hold4, e4, 16); g_held = 1; g_holdt = phone_now(); g_holdfor = HOLD_S; return;
    }
    if (g_card >= 0 && (e4[1] == CARD_OPEN_HASH || e4[2] == CARD_OPEN_HASH || e4[3] == CARD_OPEN_HASH)) {   // Triangle: the card
        set_active(g_card); screen_switch(g_card); vpage_reset(); L("Triangle: %s", A[g_card].slug); return; }                // app's screen, now
    for (int j = 0; j < 3; j++) if (g_card >= 0 && (e4[1] == CARD_EV_HASH[j] || e4[2] == CARD_EV_HASH[j] || e4[3] == CARD_EV_HASH[j])) {
        L("card button %d -> %s", j, A[g_card].slug); send_event(&A[g_card], PH_EV_CARD + j); return; }
    for (int pass = 0; pass < 2; pass++)    // a button event: the active app first, then any app that has it
        for (int k = 0; k < PH_MAXAPPS; k++) {
            if (!A[k].used || (pass == 0) != (k == g_active)) continue;
            for (int i = 0; i < A[k].nev; i++) if (e4[1] == A[k].ev[i] || e4[2] == A[k].ev[i] || e4[3] == A[k].ev[i]) {
                // ui.adjustable: Left / Right (the PHONE input context's DataAdjustableHorizontal, -1 / +1) post the
                // row's event with the step in another word: a negative step reaches the app as PH_EV_LEFT | i
                int neg = 0; for (int w = 1; w < 4; w++) if (e4[w] != A[k].ev[i] && (int32_t)e4[w] < 0 && (int32_t)e4[w] >= -16) neg = 1;
                L("event %08x -> %s #%d%s [%08x %08x %08x]", A[k].ev[i], A[k].slug, i, neg ? " (left)" : "", e4[1], e4[2], e4[3]);
                send_event(&A[k], neg ? PH_EV_LEFT | i : i); return; }
        }
}

// ---- installed apps: autostart + restart ----
#define LOADER_PORT 9021
#define LAUNCH_TRIES 3
#define LAUNCH_GAP 20.0       // seconds between launches of one app (it registers within ~1 s of starting)
static struct launch { char slug[24]; int tries, stopped, want, parked; double last, wantt; pid_t game; } g_ln[32];   // parked: a boot payload waiting for the game to close   // want: switched on (<dir>/start)
static struct launch *launch_get(const char *slug) {
    for (int i = 0; i < 32; i++) if (g_ln[i].slug[0] && !strncmp(g_ln[i].slug, slug, 24)) return &g_ln[i];
    for (int i = 0; i < 32; i++) if (!g_ln[i].slug[0]) { strncpy(g_ln[i].slug, slug, 23); return &g_ln[i]; }
    return NULL;
}
static char g_restart[24];   // an app told to stop only to be restarted (the FruitBasket app replaced by store_ensure)
static void launch_note(const char *slug, int stopped) {
    struct launch *l = launch_get(slug); if (!l) return;
    if (stopped && !strcmp(slug, g_restart)) { stopped = 0; g_restart[0] = 0; l->tries = 0; L("app %s: restarting with the new build", slug); }
    l->stopped = stopped;
}
static int elf_send(const char *path) {    // to the ELF loader, as tools/send.py does
    FILE *f = fopen(path, "rb"); if (!f) return -1;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char *b = n > 0 && n < (64 << 20) ? malloc(n) : NULL; int ok = b && fread(b, 1, n, f) == (size_t)n; fclose(f);
    if (!ok) { free(b); return -2; }
    int s = socket(AF_INET, SOCK_STREAM, 0); struct timeval tv = {5, 0};
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    struct sockaddr_in a; memset(&a, 0, sizeof a); a.sin_family = AF_INET; a.sin_port = htons(LOADER_PORT); a.sin_addr.s_addr = htonl(0x7f000001);
    int r = s < 0 || connect(s, (struct sockaddr *)&a, sizeof a) ? -3 : 0;
    for (long o = 0; !r && o < n; ) { ssize_t w = write(s, b + o, n - o); if (w <= 0) r = -4; else o += w; }
    if (s >= 0) close(s); free(b); return r;
}
// ---- crash guard ----
// A game that crashed can leave the console unstable: the next session we hook (or a payload we start in it) has taken
// the whole console down. So once a game dump appears for a game we hooked, phoned hooks nothing and starts no game
// payloads until the console reboots (GUARD holds the boot time; phoned is re-sent often). <PDIR>/unguard lifts it.
// The dump is DUMPS/PPSA38500_<epoch>, made when the game crashes (it lives ~5 s more) and deleted by Crash Report
// ~3 s after it's gone: it is polled every 2 s while the hooked game runs, and for 10 s after.
#define DUMPS "/user/devlog/system/sce_coredumps.0"
#define GUARD PDIR "/crashed"
static int g_guard; static time_t g_twfrom, g_twatch;   // the session's start; dumps since g_twfrom are looked for until g_twatch
static int dump_since(time_t t, char *name, size_t n) {
    DIR *d = opendir(DUMPS); if (!d) { static int said; if (!said++) L("crash guard: can't read %s", DUMPS); return 0; }
    struct dirent *e; struct stat st; char p[512]; int hit = 0;
    while (!hit && (e = readdir(d))) {
        if (strncmp(e->d_name, "PPSA", 4)) continue;
        snprintf(p, sizeof p, "%s/%s", DUMPS, e->d_name);
        if (!stat(p, &st) && st.st_mtime >= t) { hit = 1; snprintf(name, n, "%s", e->d_name); }
    }
    closedir(d); return hit;
}
static void guard_load(void) {
    char *b = fb_slurp(GUARD, 32, NULL); long was = b ? atol(b) : 0; free(b);
    if (was && labs(was - fb_boot_time()) < 30) { g_guard = 1; L("crash guard: on (a game crashed this boot): reboot to hook the game again"); }
    else unlink(GUARD);
}
static void guard_check(void) {
    if (g_guard || !g_twatch) return;
    char name[256];
    if (dump_since(g_twfrom - 2, name, sizeof name)) {
        g_guard = 1; g_twatch = 0; char b[32]; int n = snprintf(b, sizeof b, "%ld\n", fb_boot_time()); fb_put(GUARD, b, (size_t)n);
        L("crash guard: the game crashed (dump %s): no hooks or game payloads until the console reboots", name);
    } else if (time(NULL) > g_twatch) g_twatch = 0;
}
static void guard_tick(double t) {
    static double tl; if (t - tl < 2) return; tl = t;
    if (phone_trigger("unguard")) { g_guard = 0; g_twatch = 0; unlink(GUARD); L("crash guard: lifted (unguard)"); }
    guard_check();
}

// A payload (app.json "kind": "payload", e.g. a radio or MVFG): it never registers with us, so it is not retried, and
// it is not sent while its "running" checks (repo Running:, fbutil.h fb_running) find it already running.
// app.json "start": "boot" - once a console boot, and only while the game isn't running (MVFG: its launcher must be
// resident before the game starts); "game" - once for each game session (a radio that attaches to one game process;
// it keeps a single instance itself); else once a boot, whenever. <dir>/booted holds the boot time it was started in
// (phoned itself is re-sent often).
static int payload_once(const char *slug, const char *elf, struct launch *l) {
    char p[256], kind[16] = "", start[8] = "", run[256] = ""; snprintf(p, sizeof p, FB_APPS "/%s/app.json", slug);
    char *j = fb_slurp(p, 8192, NULL); fb_json_str(j, "kind", kind, sizeof kind); fb_json_str(j, "start", start, sizeof start);
    fb_json_str(j, "running", run, sizeof run); free(j);
    if (strcmp(kind, "payload")) return 0;
    // (switched on while the copy switched off still exits: its check still finds it - tried again for 20 s)
    int busy = fb_running(run), wait = busy && l->want && phone_now() - l->wantt < 20;
    if (!strcmp(start, "game")) {
        if (g_pid <= 0 || l->game == g_pid || g_guard || wait) return 1;
        l->game = g_pid; l->want = 0;
        if (busy) { L("payload %s: already running (%s): not sent again", slug, run); return 1; }
        int r = elf_send(elf); L("payload %s: %s for game %d", slug, r ? "launch failed" : "started", (int)g_pid); return 1;
    }
    if (wait || (l->tries && !l->want)) return 1;
    if (!strcmp(start, "boot") && g_pid > 0) { if (!l->parked) L("payload %s: the game is running, starts once it closes", slug); l->parked = 1; return 1; }   // (before the next game: not mid-game)
    l->parked = 0;
    snprintf(p, sizeof p, FB_APPS "/%s/booted", slug); char *b = fb_slurp(p, 32, NULL); long was = b ? atol(b) : 0; free(b);
    long now = fb_boot_time(); l->tries = 1;
    if (was && labs(was - now) < 30 && !l->want) { L("payload %s: already started this boot", slug); return 1; }
    l->want = 0;
    if (busy) { L("payload %s: already running (%s): not sent again", slug, run); return 1; }   // (sent by hand, or before this phoned)
    int r = elf_send(elf); L("payload %s: %s", slug, r ? "launch failed" : "started (once a boot)");
    if (!r) { char t[32]; int n = snprintf(t, sizeof t, "%ld\n", now); fb_put(p, t, (size_t)n); }
    return 1;
}
static void apps_launch(double t) {
    DIR *d = opendir(FB_APPS); if (!d) return;
    struct dirent *e; struct stat st; char p[256];
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' || strlen(e->d_name) > 23 || !strcmp(e->d_name, "phoned")) continue;   // (phoned's own package: handoff)
        snprintf(p, sizeof p, FB_APPS "/%s/disabled", e->d_name);
        if (!stat(p, &st)) { struct launch *l = launch_get(e->d_name); if (l) l->game = 0; continue; }   // (switched off: on again mid-game sends it again)
        snprintf(p, sizeof p, FB_APPS "/%s/start", e->d_name);   // switched on (FruitBasket): send it again now, even if off and on came between two checks
        if (!stat(p, &st)) { unlink(p); struct launch *l = launch_get(e->d_name); if (l) { l->want = 1; l->wantt = phone_now(); l->game = 0; } }
        snprintf(p, sizeof p, FB_APPS "/%s/app.elf", e->d_name); if (stat(p, &st)) continue;
        if (time(NULL) - st.st_mtime < 10 && strcmp(e->d_name, "fruitbasket")) continue;   // just installed: its installer starts it
        struct launch *l = launch_get(e->d_name); struct app *a = app_find(e->d_name);
        if (!l) continue;
        if (payload_once(e->d_name, p, l)) continue;   // a payload (no phone app): once a boot
        if (a) { l->stopped = 0; if (t - l->last > 60) l->tries = 0; continue; }   // running (for a while: tries again)
        if (l->stopped || l->tries >= LAUNCH_TRIES || t - l->last < LAUNCH_GAP) continue;
        l->tries++; l->last = t; int r = elf_send(p);
        L("app %s: %s (%d of %d)%s", e->d_name, r ? "launch failed" : "launched", l->tries, LAUNCH_TRIES, r == -3 ? ": no ELF loader on 9021" : "");
        if (l->tries == LAUNCH_TRIES) L("app %s: no more launches until phoned restarts", e->d_name);
    }
    closedir(d);
}

// ---- phoned updates: FruitBasket installs a newer phoned as the package "phoned" (apps/phoned: app.elf, app.json
// with its version and "restart": required / recommended). This phoned hands over to it - sends it to the ELF loader and
// exits once it has taken over (OWNER) - at start (an old phoned sent at boot runs the newest installed one) and, after
// an install, once the game isn't running (a new host mid-game wouldn't know which screens the game showed). One that
// doesn't take over in 10 s is marked bad (phoned/bad) and not tried again.
#ifndef PHONED_VERSION
#define PHONED_VERSION FB_VERSION
#endif
#define HOSTPKG FB_APPS "/phoned"
struct notify_req { char pad[45]; char message[3075]; };   // (the payload SDK's hello_world sample's layout)
int sceKernelSendNotificationRequest(int, struct notify_req *, size_t, int);
static void notify(const char *msg) { struct notify_req r; memset(&r, 0, sizeof r); snprintf(r.message, sizeof r.message, "%s", msg); sceKernelSendNotificationRequest(0, &r, sizeof r, 0); L("notified: %s", msg); }
static long g_tinst;   // the installed phoned package's build stamp (host_newer)
static int host_newer(char ver[24], char restart[16]) {   // the installed phoned package: newer than this one, not bad
    char *j = fb_slurp(HOSTPKG "/app.json", 8192, NULL); ver[0] = 0; fb_json_str(j, "version", ver, 24);
    if (restart) { restart[0] = 0; fb_json_str(j, "restart", restart, 16); } free(j);
    struct stat st; int c = ver[0] ? fb_vercmp(ver, PHONED_VERSION) : -1;
    if (c < 0 || stat(HOSTPKG "/app.elf", &st)) return 0;
    static time_t seen; static long t; if (st.st_mtime != seen) {   // (read again only when it changes)
        size_t n = 0; char *e = fb_slurp(HOSTPKG "/app.elf", 64 << 20, &n); t = fb_stamp_time(e, n, "PHSTAMP:"); free(e); seen = st.st_mtime; }
    g_tinst = t;
    if (!c && t <= fb_stamp_time(fb_stamp, sizeof fb_stamp, "PHSTAMP:")) return 0;   // the same version: newer only by its build stamp
    char id[64]; snprintf(id, sizeof id, "%s %ld", ver, t);
    char *b = fb_slurp(PDIR "/bad", 64, NULL); int bad = b && !strcmp(b, id); free(b);
    return !bad;
}
static int g_hostwait;   // a newer phoned installed, waiting for the game to close
static void stale_write(void) {   // phoned/stale: what waits for a restart (FruitBasket shows it): apps on an old screen, "phoned"
    FILE *f = fopen(PDIR "/stale.new", "w"); if (!f) return;
    for (int k = 0; k < PH_MAXAPPS; k++) if (A[k].used && A[k].stale) fprintf(f, "%s\n", A[k].slug);
    if (g_hostwait) fprintf(f, "phoned\n");
    fclose(f); rename(PDIR "/stale.new", PDIR "/stale");
}
static int handoff(const char *why) {   // 1: the newer phoned took over (this one exits)
    char ver[24]; if (!host_newer(ver, NULL)) return 0;
    char was[48] = {0}; { FILE *o = fopen(OWNER, "r"); if (o) { fread(was, 1, sizeof was - 1, o); fclose(o); } }
    L("phoned %s -> %s (%s): handing over", PHONED_VERSION, ver, why);
    if (elf_send(HOSTPKG "/app.elf")) { L("phoned %s: the ELF loader didn't take it, tried again later", ver); return 0; }   // (not its fault)
    for (int i = 0; i < 100; i++) { usleep(100000); char b[48] = {0}; FILE *o = fopen(OWNER, "r"); if (o) { fread(b, 1, sizeof b - 1, o); fclose(o); }
        if (b[0] && strcmp(b, was)) { L("phoned %s took over", ver); return 1; } }
    L("phoned %s didn't start in 10 s: this one stays, and won't try that one again", ver);
    FILE *f = fopen(PDIR "/bad", "w"); if (f) { fprintf(f, "%s %ld", ver, g_tinst); fclose(f); }
    g_hostwait = 0; stale_write(); return 0;
}
static void host_tick(double t) {   // every 5 s: a newer phoned installed? hand over now, or once the game closes
    static double tl; if (t - tl < 5) return; tl = t;
    char ver[24], restart[16]; int newer = host_newer(ver, restart);
    if (newer && g_pid > 0 && !g_hostwait) {
        g_hostwait = 1; stale_write(); L("phoned %s installed: it takes over once the game closes", ver);
        if (!strcmp(restart, "required")) notify("FruitBasket updated: close the game to finish the update");
    }
    if (newer && g_pid <= 0) handoff("installed");   // (taken over: the owner check below ends this one)
    if (!newer && g_hostwait) { g_hostwait = 0; stale_write(); }
}

static void sha_hex(const void *b, size_t n, char h[65]) { struct sha256 s; sha256_init(&s); sha256_update(&s, b, n); sha256_hex(&s, h); }
static void store_ensure(void) {
    char ver[16], have[16] = "", want[65] = "", sha[65], bsha[65], why[48] = "";
    fb_json_str((const char *)STORE_JSON, "version", ver, sizeof ver);
    mkdir(FB_APPS "/fruitbasket", 0777);
    size_t n = 0; char *elf = fb_slurp(FB_APPS "/fruitbasket/app.elf", 64 << 20, &n), *j = fb_slurp(FB_APPS "/fruitbasket/app.json", 8192, NULL);
    fb_json_str(j, "version", have, sizeof have); fb_json_str(j, "sha256", want, sizeof want);
    sha_hex(STORE_ELF, STORE_ELF_SIZE, bsha);
    if (elf) sha_hex(elf, n, sha);
    if (!elf || n < 4 || memcmp(elf, "\x7f" "ELF", 4)) snprintf(why, sizeof why, "missing");
    else if (!have[0] || fb_vercmp(have, ver) < 0) snprintf(why, sizeof why, "%s -> %s", have[0] ? have : "?", ver);
    else if (want[0] ? strcmp(sha, want) : (!fb_vercmp(have, ver) && strcmp(sha, bsha))) snprintf(why, sizeof why, want[0] ? "damaged" : "differs from the built-in copy");
    else if (!fb_vercmp(have, ver) && strcmp(sha, bsha) && fb_stamp_time(elf, n, "FBSTAMP:") < fb_stamp_time((const char *)STORE_ELF, STORE_ELF_SIZE, "FBSTAMP:"))
        snprintf(why, sizeof why, "%s, an older build", have);   // the same version: the built-in one is the newer build
    free(elf); free(j);
    if (!why[0]) { L("FruitBasket app %s installed", have); return; }
    // its app.json with the file's sha256 (else a FruitBasket put there later, e.g. its own update, looked "different from the built-in copy")
    char js[STORE_JSON_SIZE + 128]; size_t jn = STORE_JSON_SIZE; while (jn && STORE_JSON[jn - 1] != '}') jn--;
    if (jn) { jn--; while (jn && (STORE_JSON[jn - 1] == '\n' || STORE_JSON[jn - 1] == ' ')) jn--; }
    int jl = jn ? snprintf(js, sizeof js, "%.*s,\n \"sha256\": \"%s\"\n}\n", (int)jn, (const char *)STORE_JSON, bsha) : 0;
    int r = fb_put(FB_APPS "/fruitbasket/app.elf", STORE_ELF, STORE_ELF_SIZE) || (jl > 0 ? fb_put(FB_APPS "/fruitbasket/app.json", js, (size_t)jl) : fb_put(FB_APPS "/fruitbasket/app.json", STORE_JSON, STORE_JSON_SIZE));
    L("FruitBasket app %s: %s", why, r ? "install failed" : "installed");
    if (!r) { FILE *f = fopen(FB_APPS "/fruitbasket/stop", "w"); if (f) fclose(f); snprintf(g_restart, sizeof g_restart, "fruitbasket"); }   // a running older copy exits; apps_launch starts this one
}

// FruitBasket updated from inside itself: it keeps running the old build until the game closes or restarts; then the
// old copy stops and apps_launch starts the new one. (Swapping it in game, once you left it, crashed the game once: its
// screen was still loaded while the phone's app list emptied and refilled)
static void pending_apply(const char *why) {
    struct stat st; if (stat(FB_APPS "/fruitbasket/pending", &st)) return;
    unlink(FB_APPS "/fruitbasket/pending");
    FILE *f = fopen(FB_APPS "/fruitbasket/stop", "w"); if (f) fclose(f); snprintf(g_restart, sizeof g_restart, "fruitbasket");
    L("FruitBasket app: its update takes over (%s)", why);
}

int main(void) {
    mkdir(ROOT, 0777); mkdir(PDIR, 0777); mkdir(FB_APPS, 0777);
    g_f = fopen(PDIR "/phoned.log", "a"); unlink(PDIR "/stop");
    L("---- FruitBasket %s phoned %s start (protocol %d, %d framework files, %u bytes)", FB_VERSION, PHONED_VERSION, PH_VER, NFILES, TOTAL + APPAREA);
    if (FB_COMPAT_PHONE_ICONS) L("compatibility mode: Plexify icon + static theme, FruitBasket icon");
    if (handoff("start")) { if (g_f) fclose(g_f); return 0; }   // a newer phoned is installed: it runs instead
    fb_put(PDIR "/version", PHONED_VERSION "\n", strlen(PHONED_VERSION) + 1);   // (FruitBasket shows it: Installed)
    unlink(PDIR "/stale");
    store_ensure();
    pending_apply("phoned started");   // (an older copy still running from before the handoff)
    guard_load();
    char tok[48]; snprintf(tok, sizeof tok, "phoned %d-%.6f", (int)getpid(), phone_now());
    { FILE *o = fopen(OWNER, "w"); if (o) { fputs(tok, o); fclose(o); } }
    { FILE *o = fopen("/data/gta6-fm/phoned.owner", "r+"); if (o) { fputs(tok, o); fclose(o); } }   // a pre-0.1 host: exits
    g_sock = socket(AF_INET, SOCK_DGRAM, 0);
    { int one = 1; setsockopt(g_sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
      const int buffers[] = {4 << 20, 512 << 10, 256 << 10, 128 << 10};
      for (size_t i = 0; i < sizeof buffers / sizeof buffers[0]; i++)
          if (!setsockopt(g_sock, SOL_SOCKET, SO_RCVBUF, &buffers[i], sizeof buffers[i])) break;
      if (FB_COMPAT_PHONE_ICONS) {
          int effective = 0; socklen_t size = sizeof effective;
          if (!getsockopt(g_sock, SOL_SOCKET, SO_RCVBUF, &effective, &size)) L("Phone receive buffer: %d bytes", effective);
      }
      struct sockaddr_in a; memset(&a, 0, sizeof a); a.sin_family = AF_INET; a.sin_port = htons(PH_PORT); a.sin_addr.s_addr = htonl(0x7f000001);
      for (int i = 0; i < 50 && bind(g_sock, (struct sockaddr *)&a, sizeof a); i++) usleep(100000);   // an older host may still hold the port
    }
    int state = 0; uint32_t wseen = 0, eseen = 0, lastcalls = 0, hits[NFILES + 1] = {0}; double towner = 0, tseen = 0, tlog = 0, t0 = phone_now(), tlaunch = 0; int ready = 0;
    struct stat st;
    double full_tick = 0;
    while (1) {
        const int smooth = FB_COMPAT_PHONE_ICONS && state == 2 ? digamma_smooth_play() : 0;
        if (smooth == 2) digamma_video_wait(full_tick);
        else usleep(smooth ? FB_DIGAMMA_POLL_US : state == 2 ? 20000 : 5000);
        double t = phone_now();
        net_poll(t);
        double video_time = video_now();
        // Keep all other host work on its normal cadence while servicing gameplay.
        if (smooth && video_time >= full_tick && video_time - full_tick < 0.020) {
            digamma_service_video(video_time, smooth == 2);
            continue;
        }
        full_tick = video_time;
        if (!stat(PDIR "/stop", &st)) break;
        apps_timeout(t);
        if (t - t0 > 3 && t - tlaunch > 2) { tlaunch = t; apps_launch(t); }   // (3 s: running apps register first)
        host_tick(t);
        if (!ready && t - t0 > 4) { ready = 1;   // started, its apps and boot payloads launched: say so (the PS5's own notification)
            notify(g_guard ? "FruitBasket: the game crashed last time - restart the PS5 before playing" : g_pid > 0 ? "FruitBasket is ready - open the phone" : "FruitBasket is ready - launch the game"); }
        if (t - towner > 1.0) { towner = t; FILE *o = fopen(OWNER, "r"); char b[48] = {0}; if (o) { fread(b, 1, sizeof b - 1, o); fclose(o); }
            if (b[0] && strcmp(b, tok)) { L("---- superseded by a newer host (%s), exiting and leaving the hooks to it", b); if (g_f) fclose(g_f); return 0; } }
        if (g_mlost && g_pid > 0) {   // the game freed our models (a session / loading change): models, grid objects and values again
            g_mlost = 0; g_mstate = g_mreg = g_gstate = 0; memset(g_ust, 0, sizeof g_ust);
            g_mretry = g_mcan = g_gretry = 0; memset(g_uretry, 0, sizeof g_uretry); memset(g_ucan, 0, sizeof g_ucan); g_gobj = g_goff = g_gity = g_gbty = 0;
            g_gbusy = g_focus = 0; g_ngo = 0; g_gdirty = 1; g_tab3 = -2; g_armed = -1; g_inapp = g_held = 0; memset(g_iset, 0, sizeof g_iset); memset(g_tset, 0, sizeof g_tset);
            sync_reset(); set_int(3, 0); card_update();
        }
        if (t - tseen > (state == 2 ? 1.0 : 0.02)) {
            tseen = t; pid_t p = find_gta();
            if (p != g_pid) {
                if (g_pid > 0) { L("game %d gone", (int)g_pid); if (g_twatch) g_twatch = time(NULL) + 10; }   // a crash's dump can come later
                if (FB_COMPAT_PHONE_ICONS) for (int k = 0; k < PH_MAXAPPS; k++)
                    if (A[k].used) compat_pics_reset(&A[k]);
                g_pid = p; state = 0; g_mstate = g_mreg = g_gstate = 0; memset(g_ust, 0, sizeof g_ust);
                g_mretry = g_mcan = g_gretry = 0; memset(g_uretry, 0, sizeof g_uretry); memset(g_ucan, 0, sizeof g_ucan); g_htype = g_gobj = g_goff = g_gity = g_gbty = 0;
                g_gbusy = g_focus = 0; g_ngo = 0; g_gdirty = 1; g_tab3 = -2; g_alt = 0; g_page = 0; g_vpage = g_vtab = 0; g_armed = -1; g_active = -1; g_inapp = g_held = g_onpage = 0; memset(g_iset, 0, sizeof g_iset); memset(g_tset, 0, sizeof g_tset);
                set_int(3, 0); card_update();   // values again for the new session
                seen_reset(); pending_apply(p < 0 ? "the game closed" : "a new game");
                if (p < 0) continue;
                g_cr3 = proc_cr3(p); L("game %d found", (int)p); if (!g_cr3) { L("no page tables yet"); g_pid = -1; continue; }
                guard_check();   // (the last session's dump, if it came after its last check: before we hook this one)
                if (g_guard) { L("game %d: not hooked (crash guard: reboot first)", (int)p); state = 4; } else { g_twfrom = time(NULL); g_twatch = (time_t)1 << 62; }   // watched while it runs
            }
        }
        guard_tick(t);
        if (g_pid < 0) continue;
        if (state == 0) {
            int r = install();
            if (r == 0) { state = 1; eseen = rdw(EIDX); wseen = 0; memset(hits, 0, sizeof hits); }
            else if (r == -2) state = 3;
            continue;
        }
        if (state >= 3) continue;   // (3: hooking failed; 4: not hooked, crash guard)
        if (phone_trigger("killgame")) { L("killgame: ending game process %d (rc %d)", (int)g_pid, kill(g_pid, SIGKILL)); continue; }
        if (state == 2) edit_poll();      // first: a load is waiting on it
        wk_poll(&wseen); model_tick(t); ui_tick(t); grid_learn(t); grid_tick(t); pics_tick(t);
        if (state == 1) { int r = fill(); if (r == 0) state = 2; else if (r < 0) state = 3; continue; }
        for (int i = 0; i < (int)rdw(NTAB) && i < NFILES + 1; i++) {
            uint32_t h = rdw(TAB + 0x40 * i + 0x30);
            if (h != hits[i]) {
                int pg = i == 0 && g_alt;
                if (pg) L("swapped in page %d (x%u) at .%03.0f", g_armed, h, ms()); else L("swapped in %s (x%u) at .%03.0f", i == NFILES ? "app screen" : FILES[i].name, h, ms());
                if ((pg && g_armed > 0) || i == NFILES) { focus_loaded(); g_onpage = pg ? g_armed : 0; }
                if (g_active >= 0 && i == NFILES && A[g_active].single) vpage_force();   // its screen is up: the page value again
                if (g_active >= 0 && ((pg && g_armed > 0) || i == NFILES)) send_event(&A[g_active], PH_EV_PAGE + (pg ? g_armed : 0));   // the app: page n is on screen
                hits[i] = h;
                if (i == 0 && !g_alt && h) { g_alt = 1; L("launcher in: the page slot takes its table entry"); page_arm(-1, 0); }
                else if (pg || i == NFILES) {   // loaded: the next page armed for L1 / R1 (App tab_hotkey: page p -> p + 1, its
                    int nx = tab_next(g_active, pg ? g_armed : 0);   // the hotkey's page armed ahead, else disarmed (the game's own use of that screen gets the original)
                    if (nx > 0) page_arm(g_active, nx); else if (pg) page_arm(-1, 0); } }
        }
        { static uint32_t late[NFILES];   // loads that stopped waiting for an edit (they got the game's own file)
          for (int i = 0; i < NFILES && i < (int)rdw(NTAB); i++) {
              uint32_t n = rdw(TAB + 0x40 * i + 0x28);
              if (n > late[i]) L("%s: a load stopped waiting for its edit (%u time(s)): that load kept the game's own", FILES[i].name, n);
              late[i] = n; } }
        { static uint32_t li = 0xffffffffu; uint32_t n = rdw(LIDX);   // diagnostics: every file the game loads (size,
          if (li == 0xffffffffu || n - li > 8) li = n > 8 ? n - 8 : 0; // head, tail: tools name them from the extract)
          for (; li != n; li++) { uint8_t r[0x20]; if (dr(LRING + (li & 7) * 0x20, r, sizeof r)) break;
              L("load %u %016lx%016lx %016lx", *(uint32_t *)r, (unsigned long)__builtin_bswap64(*(uint64_t *)(r + 8)),
                (unsigned long)__builtin_bswap64(*(uint64_t *)(r + 16)), (unsigned long)__builtin_bswap64(*(uint64_t *)(r + 24))); } }
        if (t - tlog > 60) { tlog = t; uint32_t c = rdw(CALLS); L("alive: %u file loads (+%u), grid appends %u (arrays grown %u)", c, c - lastcalls, rdw(GCNT), rdw(GROWN)); lastcalls = c; }
        uint32_t ei = rdw(EIDX);
        if (ei - eseen > 64) eseen = ei - 64;
        for (; eseen != ei; eseen++) {
            uint32_t e4[4]; if (dr(EENT + (eseen & 63) * 16, e4, 16)) continue;
            if (e4[0] == CELLPHONE) on_event(e4);
        }
        focus_tick(t); fpage_tick(t);
        if (g_active >= 0) screen_switch(g_active);   // no-op while TAB[3] already holds the active app's page
        if (FB_COMPAT_PHONE_ICONS) {
            digamma_service_video(video_now(), digamma_smooth_play() == 2);
        }
        values_sync();
    }
    for (int k = 0; k < PH_MAXAPPS; k++) if (A[k].used) { reply(&A[k], &A[k].addr, PH_RESET, A[k].slug, A[k].token); pics_release(&A[k]); }
    if (g_pid > 0 && state >= 1 && state != 4) uninstall();
    L("---- phoned stop"); if (g_f) fclose(g_f);
    return 0;
}
