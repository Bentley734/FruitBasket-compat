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
// Control block CTL (ctl.inc: the free end of libSceNpCppWebApi.prx's data page) is shared with the caves and apps
// (phoned/ctl): see docs/internals.md.
// Triggers in /data/fruitbasket/phoned: stop (remove the hooks + exit), killgame (end the game: test restarts).
// The FruitBasket app (the store) is built into phoned: at start phoned installs it when it is missing, older than
// the built-in copy, or damaged (its app.elf doesn't match the SHA-256 in its app.json or of the built-in copy).
// Installed apps (/data/fruitbasket/apps/<slug>/app.elf): started through the ELF loader (127.0.0.1:9021) when phoned
// starts and again when one dies (no heartbeat), up to LAUNCH_TRIES times. Not: apps that stopped themselves (stop
// trigger) and apps with a file named "disabled" in their folder.
#include <stdint.h>
#include <poll.h>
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
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <dirent.h>
#include <ps5/kernel.h>
#include "copy_bounds.h"

#ifndef FB_LEONIDA_PROFILE
#define FB_LEONIDA_PROFILE 0
#endif
#include "proto.h"
#include "files.h"           // framework edit programs (launcher, home, tile) + the needles the load cave finds files by
#include "caves.h"
#include "store.h"           // the FruitBasket app (STORE_ELF, STORE_JSON): phoned installs / repairs it
#include "sha256.h"
#include "fbutil.h"

#define TITLE "PPSA38500"
#define ROOT  FB_ROOT
#define PDIR   ROOT "/phoned"
#define OWNER PDIR "/owner"            // single instance: the newest host wins
#define HOST_ID 0x50484f4eu           // 'PHON': CTL APPID of the host's models
#define MODEL0 "PhoneApp"
#define MODEL1 "PhoneAppUI"
#define MODEL2 "PhoneCard"             // the home-screen card's models
#define MODEL3 "PhoneCardUI"
#define MENT  (CTL + 0x3d0)   // 2 x u64 handle entries of models 2, 3
#define MSLOT (CTL + 0x3e0)   // 3 x {u32 handle, u32 owner} (ASEL 4, 5, 6)
#define MODEL4 "PhoneNav"              // the active app's page (single-screen apps: panels bound to it)
#define MENT4 (CTL + 0x3f8)   // u64 handle entry of model 4
#define MODEL5 "PhoneExt"              // more app values (PH_CAP_EXT): the page again (slot 10), app int 4, texts 6, 7
#define MODEL6 "PhoneExt2"             // app ints 5, 6, texts 8, 9
#define MENT5 (CTL + 0x400)   // 2 x u64 handle entries of models 5, 6 (MENT4 + 8 * (k - 4))
#define MSLOT5 (CTL + 0x410)  // 2 x {u32 handle, u32 owner} of models 5, 6 (ASEL 7, 8)
#define NMODEL 7
#define LOAD_MAX 0x3c0                // the load cave's room (the event cave is 0x400 after it)
#define APPAREA (4u << 20)            // buffer room for app screens (append-only: a screen the game parsed is never overwritten)
_Static_assert(NFILES == 3, "framework files: launcher, home, tile");

// ---- eboot sites / caves ----
#define SITE  0x209de30ull   // load
#define CAVE  0x805af100ull
#define ESITE 0x33ae110ull   // event
#define ECAVE 0x805af500ull
#define WSITE 0x25ca33cull   // walker
#define WCAVE 0x805af600ull
#define NSITE 0x71604f0ull   // notify (script thread)
#define NCAVE 0x805ae200ull
#define GCAVE 0x805aea00ull   // grid (called from NCAVE)
#define PSITE 0x707c1d0ull   // always-on (PLAYER_PED_ID's handler: script threads, every frame; pp.asm)
#define PCAVE 0x805af700ull
static const uint8_t ORIG[8]  = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56};
static const uint8_t EORIG[8] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56};
static const uint8_t WORIG[8] = {0xc6, 0x85, 0x5b, 0xfd, 0xff, 0xff, 0x01, 0xc7};
static const uint8_t NORIG[8] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56};
static const uint8_t PORIG[8] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56};

// ---- control block (see docs/internals.md) ----
#define CTL   CTL_VA        // caves.h, from ctl.inc: 0x8073e000 (0.2.2 and older: 0xE7C2000, the game's own table - issue #8)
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
#define SBIN  (CTL + 0xee0)   // 4 x u32 threads inside hook i's code (spring.inc: nt, load, ev, wk)        FROZEN
#define SBEN  (CTL + 0xef0)   // 4 x u32 1 = hook i's code runs (0: the site runs the game's own code)       FROZEN
#define SBIN2 (CTL + 0xe98)   // u32 SBIN of the always-on hook (its own springboard block, spring.inc)       FROZEN
#define SBEN2 (CTL + 0xe9c)   // u32 SBEN of the always-on hook                                                FROZEN
#define CTLVER (CTL + 0x7f0)  // u32 CTL_LAYOUT (caves.h) of the host that set the control block up        FROZEN
#define SESSION (CTL + 0x7f4) // u32 this game session's id: phoned/seen (screens the game showed) is for it FROZEN
#define NCREQ (CTL + 0xe40)   // u32 native call (nt.asm): 1 = call, 2 busy, 3 done; block NCREQ..+0x9c, args 16 x u64 at CTL + 0x650 (apps write it)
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
#define WN2   (CTL + 0x780)   // u32 1 = the same request also applies WLIST2 to model WSEL2 (nt.asm)
#define WSEL2 (CTL + 0x784)
#define WLIST2 (CTL + 0x788)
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

// ---- hooks: springboards (sb.asm, spring.inc) and the hooks' code behind them ----
// Each site jumps to its springboard entry, written once per game and never changed. The entry counts the threads in
// the hook's code (SBIN) and runs it only while SBEN is set; the code goes back to the entry's tail, which runs the
// site's displaced instructions. So a host replaces a hook's code while the game runs: SBEN 0, wait for SBIN 0, rewrite,
// SBEN 1. A thread counts itself in (a locked add) before it reads SBEN: once the host has cleared SBEN and then reads
// SBIN 0, no thread is in the code and none can enter it. Meanwhile the site runs the game's own code.
#define SPRING 0x805ae000ull   // 4 entries of 0x40 (spring.inc)
#define SB_N   0x100
#define SPRING2 0x805ae100ull  // the always-on hook's entry (sb2.asm; FruitBasket 0.2: a game hooked by a pre-0.2.0 test build gets it added)
#define SB2_N  0x40
// The code space (fbcode.h, cp_*): the free end of the game module mapped at 0x801a0000; its top 8 KB is phoned's own
// code (spring.inc), the rest is handed out
#define CP_END 0x805ac04eull
#define CP_LO  0x805ac0c0ull
#define CP_HI  0x805ae000ull   // (above: phoned's own code, spring.inc: 0x805ae000..0x805b0000)
#define CP_N   64
#define CODEF  PDIR "/code"
static const uint8_t CP_SIG[16] = {0x48,0x83,0x3d,0xc2,0xe0,0x18,0x00,0x00,0x75,0xac,0xeb,0xb6,0x31,0xdb,0xeb,0xe7};   // its last code bytes
static int cp_module(void) {   // 1 the module is the known build, 0 another, -1 not loaded yet (unreadable, or still zero)
    uint8_t sig[16], m[16]; if (dr(CP_END - 16, sig, 16) || dr(0x801a0010ull, m, 16)) return -1;
    if (!memcmp(sig, CP_SIG, 16)) return 1;
    // at the game's start the module's place may be mapped before its code is in: no prologue at its first function
    // yet, or the tail still zero - not loaded yet (asked again), not another build
    if (allz(sig, 16) || allz(m, 16) || m[0] != 0x55) return -1;
    static pid_t said; if (said != g_pid) { said = g_pid; L("code space module: last code bytes %02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x, first %02x%02x%02x%02x",
        sig[0], sig[1], sig[2], sig[3], sig[4], sig[5], sig[6], sig[7], sig[8], sig[9], sig[10], sig[11], sig[12], sig[13], sig[14], sig[15], m[0], m[1], m[2], m[3]); }
    return 0;
}
#define G_MAX  0x640
enum { H_NT, H_LOAD, H_EV, H_WK, H_PP, NHOOK };
#define NCORE 4               // hooks 0..3: one springboard block, all or none; H_PP: on its own
#define HALL ((1u << NHOOK) - 1)
#define HCORE ((1u << NCORE) - 1)
static const struct hook { const char *name; uint64_t site; const uint8_t *orig; int nops; uint64_t code; int max; const char *hex; const char *const *old; } HK[NHOOK] = {
    { "notify", NSITE, NORIG, 1, NCAVE, 0x770, NT_HEX, (const char *const[]){ "\x50\x51\x48\x8b\x07", "\x83\x3c\x25", "\xF0\xFF\x04\x25", 0 } },
    { "load", SITE, ORIG, 1, CAVE, LOAD_MAX, LOAD_HEX, (const char *const[]){ 0 } },
    { "event", ESITE, EORIG, 1, ECAVE, 100, EV_HEX, (const char *const[]){ 0 } },
    { "walker", WSITE, WORIG, 2, WCAVE, 0xc0, WK_HEX, (const char *const[]){ "\xc6\x85\x5b\xfd", 0 } },   // (old: earlier builds' first bytes)
    { "always-on", PSITE, PORIG, 1, PCAVE, 0x1c0, PP_HEX, (const char *const[]){ 0 } } };
static uint8_t g_hc[NHOOK][0x770], g_gc[G_MAX], g_sb[SB_N], g_sb2[SB2_N]; static int g_hn[NHOOK], g_gn;   // this build's code
static unsigned g_hmask = HCORE;   // the hooks this phoned runs (H_PP: once its site is ours, with this build's springboard)
static uint64_t sbin(int h) { return h == H_PP ? SBIN2 : SBIN + 4 * h; }
static uint64_t sben(int h) { return h == H_PP ? SBEN2 : SBEN + 4 * h; }
static int g_nt;      // notify + grid code are this build's and on: models and grid entry available
static int g_legacy;  // the game has hooks this phoned can't take over (an older FruitBasket's): until the game restarts
static void stale_write(void);
static int hooks_decode(void) {
    memset(g_hc, 0, sizeof g_hc); memset(g_gc, 0, sizeof g_gc);   // (the areas' zero padding)
    if (hexb(SB_HEX, g_sb, sizeof g_sb) != SB_N || hexb(SB2_HEX, g_sb2, sizeof g_sb2) != SB2_N) { L("springboards: not %d bytes", SB_N); return -1; }
    for (int h = 0; h < NHOOK; h++) if ((g_hn[h] = hexb(HK[h].hex, g_hc[h], HK[h].max)) < 0) { L("%s code too big for its area", HK[h].name); return -1; }
    if ((g_gn = hexb(G_HEX, g_gc, G_MAX)) < 0) { L("grid code too big for its area"); return -1; }
    return 0;
}
static uint64_t sb_entry(int h) { return h == H_PP ? SPRING2 : SPRING + 0x40ull * h; }
// A hook's code is compared and written as its whole area (HK max, G_MAX), zero-padded after the code: an update
// to a shorter build clears the old tail, and an old build with extra bytes still counts as different.
static int hook_same(int h) {   // 1: the game has this build's code for hook h (notify: and the grid code it calls)
    uint8_t cur[0x770]; if (prw(HK[h].code, cur, HK[h].max, 0) || memcmp(cur, g_hc[h], HK[h].max)) return 0;
    if (h == H_NT) { uint8_t g[G_MAX]; if (prw(GCAVE, g, G_MAX, 0) || memcmp(g, g_gc, G_MAX)) return 0; }
    return 1;
}
static int area_free(uint64_t a, int n, const uint8_t *mine, const char *const *old) {   // zero, or our code (this or an earlier build)
    uint8_t cur[0x770]; if (prw(a, cur, n, 0)) return 0;
    if (allz(cur, n) || !memcmp(cur, mine, 4)) return 1;
    for (; old && *old; old++) if (!memcmp(cur, *old, strlen(*old))) return 1;
    return 0;
}
static int hooks_drain(unsigned mask) {   // the hooks in mask off, then wait (<= 5 s) until no thread is inside them: 1 drained
    for (int h = 0; h < NHOOK; h++) if ((mask >> h & 1) && w32(sben(h), 0)) return 0;
    for (int i = 0; i < 500; i++) {
        usleep(10000); int busy = 0;
        for (int h = 0; h < NHOOK; h++) if (mask >> h & 1) { uint32_t in = 1; if (dr(sbin(h), &in, 4)) return 0; busy |= in != 0; }
        if (!busy) return 1;
    }
    return 0;
}
// After a rewrite, a hook stays off for SETTLE before it is on again: a thread can fetch the code's old bytes ahead of
// counting itself in; it then reads SBEN 0 and takes the tail, as long as SBEN stays 0 for longer than it runs ahead
// (the springboard test shows a crash without this wait)
#define SETTLE_US 20000
static int hooks_on(unsigned mask) { int e = 0; for (int h = 0; h < NHOOK; h++) if (mask >> h & 1) e |= w32(sben(h), 1); return e; }
static int hook_write(int h) {   // only while hook h is off and drained, or not reachable yet (the whole area: see hook_same)
    if (h == H_NT && prw(GCAVE, g_gc, G_MAX, 1)) return -1;
    return prw(HK[h].code, g_hc[h], HK[h].max, 1);
}
static uint32_t session_new(void) { uint32_t v = (uint32_t)(phone_now() * 1000.0) ^ ((uint32_t)getpid() << 16); return v ? v : 1; }

// ---- the app registry ----
struct app {
    int used, ready;                       // ready: the whole screen file arrived
    char slug[24], name[48]; uint32_t token; struct sockaddr_in addr; double heard;
    char version[16];                      // (from 0.2.0 clients; else empty)
    uint8_t glyph, nev, card, card_art, card_hotkey, card_off; uint32_t ev[PH_MAXEV_ALL], id;   // nev: with the extension
    uint32_t ssize, sgot; uint8_t *screen, *got;   // screen files (pages, concatenated) + which chunks arrived
    int npages, tabs, single; uint32_t poff[PH_MAXPAGES], psz[PH_MAXPAGES];
    uint64_t soff; uint64_t sbuf;          // where its screen is in the game's buffer (sbuf = that buffer)
    uint64_t full_buf;                     // the buffer its screen did not fit in (said once)
    int32_t iv[PH_INTS]; char tv[PH_TEXTS][PH_TEXTLEN];
    uint32_t build; int stale, tagged;   // tagged: PH_REG_TAGGED             // build: proto.h; stale: shows the build the game saw first this session
    uint8_t *own; uint32_t osize; int onp; uint32_t opoff[PH_MAXPAGES], opsz[PH_MAXPAGES];   // (stale: its own screen, back for the next game)
    uint8_t live_picture, live_page, live_visible, legacy_video, legacy_flags;
    int npics; struct pic { uint64_t key; uint32_t size, ngot; uint16_t w, h; uint8_t fmt, done, gen, clash, repaint; uint8_t *data, *got, *orig, *stage; uint64_t tex, mem, owned; uint16_t nre; double tre; char painted[65];
        uint8_t *live_frame, *live_pixels;   // complete next frame, and what we last painted
        uint8_t live_pending, live_blocked;
        double live_due;
    } pic[PH_MAXPICS];   // owned: the texture painted at mem; painted: sha256 of what the last good static write put there; repaint: the last write failed   // nre, tre: repaints of this texture memory (pic_tick)   // stage: a new generation arriving
};
static struct app A[PH_MAXAPPS];
#include "legacy_video.h"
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
    {"load", SITE, 0xe396e7eb}, {"event", ESITE, 0x70acf1b9}, {"walker", WSITE, 0xc46425f2}, {"notify", NSITE, 0x61d0b7da},
#if !FB_LEONIDA_PROFILE
    {"always-on", PSITE, 0xcf7c7ea3},
#endif
};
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
// The control block's page (ctl.inc): the module's own data page, past its data, so the game can write it like that data.
// Checked before phoned first writes there: the whole block readable (mapped), the page writable for the game in its
// VM map (when the kernel lists it: a layout we can't read only skips this check), and zero or our own (APPID). Not
// mapped or not writable yet: asked again (a game that is starting); not zero and not ours: off for the session.
static int ctl_vm_writable(uint64_t a, size_t n) {   // 1 yes, 0 no, -1 can't tell (no VM map, one we can't read, or not in it)
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, (int)g_pid}; size_t len = 0;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) || !len) return -1;
    len += len / 4; char *b = malloc(len); if (!b) return -1;
    if (sysctl(mib, 4, b, &len, NULL, 0)) { free(b); return -1; }
    int r = -1, code = 0;   // (code: the map also holds a hook site as executable - else its layout isn't the one we know)
    // (records are packed at kve_structsize - 0x90 on the PS5, the path cut short - far less than the struct: read
    // only the fields up to kve_protection)
    for (size_t o = 0; o + offsetof(struct kinfo_vmentry, kve_protection) + sizeof(int) <= len; ) {
        const struct kinfo_vmentry *e = (const void *)(b + o);
        if (e->kve_structsize < (int)(offsetof(struct kinfo_vmentry, kve_protection) + sizeof(int)) || o + (size_t)e->kve_structsize > len) break;
        if (e->kve_start <= SITE && SITE < e->kve_end && (e->kve_protection & KVME_PROT_EXEC)) code = 1;
        if (e->kve_start <= a && a + n <= e->kve_end) r = (e->kve_protection & KVME_PROT_WRITE) ? 1 : 0;
        o += (size_t)e->kve_structsize;
    }
    free(b); return code ? r : -1;
}
static int ctl_place(void) {   // 0 ok, -1 not yet (asked again), -2 not for this session
    // (a starting game maps the module's data before it's writable: seen at 1 s, writable later - so "not yet")
    static uint8_t b[CTL_N]; static pid_t said;
    if (dr(CTL, b, CTL_N)) { if (said != g_pid) { said = g_pid; L("control block %#llx: not mapped yet - waiting", (unsigned long long)CTL); } return -1; }
    int w = ctl_vm_writable(CTL, CTL_N);
    if (!w) { if (said != g_pid) { said = g_pid; L("control block %#llx: not writable for the game yet - waiting", (unsigned long long)CTL); } return -1; }
    if (w < 0) { static int said; if (!said++) L("control block: VM map not readable, going by the module's layout"); }
    uint32_t app; memcpy(&app, b + (APPID - CTL), 4);
    if (!allz(b, CTL_N) && app != HOST_ID) { L("control block %#llx: not zero and not ours (another payload's?) - off for this session", (unsigned long long)CTL); return -2; }
    return 0;
}
static int ctl_reset(uint32_t session) {   // zeroed but for the springboard cells and our registered models (root names can't be registered twice per session)
    static uint8_t z[CTL_N], keep[0x100], keep2[0x50]; int kept = 0;
    if (!dr(CTL + 0xf80, keep, sizeof keep) && *(uint32_t *)keep == 9 && *(uint64_t *)(keep + 0x58) && rdw(APPID) == HOST_ID) kept = 1;
    if (kept) dr(MENT, keep2, sizeof keep2);
    // (never SBIN / SBEN, SBIN2 / SBEN2: a thread between its count in and out would leave SBIN wrapped)
    if (dw(CTL, z, SBIN2 - CTL) || dw(SBEN2 + 4, z, SBIN - (SBEN2 + 4)) || dw(SBEN + 16, z, CTL + CTL_N - (SBEN + 16))) { L("control block not writable"); return -1; }
    if (kept) { dw(CTL + 0xf80, keep, sizeof keep); dw(MENT, keep2, sizeof keep2); L("kept the registered models across the reset"); }
    uint8_t tab[0x40 * NFILES]; file_table(tab);
    if (w32(APPID, HOST_ID) || dw(TAB, tab, sizeof tab) || w32(NTAB, NFILES) || w32(ALLOC, TOTAL + APPAREA) || w32(CTLVER, CTL_LAYOUT) || w32(SESSION, session)) return -1;
    return 0;
}
// The always-on hook (H_PP) has its own springboard block, so a game hooked by an older phoned (the four only) gets it
// added while it runs. Its site: 1 ours (this build's springboard: run and updated like the four), 0 the game's own
// (added), -1 anything else (left alone).
static int pp_site(void) {
    uint8_t s[8], j[8]; jmp_at(j, PORIG, PSITE, SPRING2, HK[H_PP].nops);
    if (prw(PSITE, s, 8, 0)) return -1;
    return !memcmp(s, j, 8) ? 1 : !memcmp(s, PORIG, 8) ? 0 : -1;
}
static int pp_add(void) {   // its site is the game's own (unreachable code and counters): code, springboard, then the site (off)
    uint8_t cur[SB2_N], j[8];
    if (prw(SPRING2, cur, SB2_N, 0) || !(allz(cur, SB2_N) || !memcmp(cur, g_sb2, SB2_N))) { L("always-on hook: springboard area not free: off"); return -1; }
    if (!area_free(PCAVE, g_hn[H_PP], g_hc[H_PP], HK[H_PP].old)) { L("always-on hook: code area not free: off"); return -1; }
    if (w32(SBEN2, 0) || w32(SBIN2, 0) || hook_write(H_PP)) { L("always-on hook: code write failed: off"); return -1; }
    if (prw(SPRING2, g_sb2, SB2_N, 1) || prw(SPRING2, cur, SB2_N, 0) || memcmp(cur, g_sb2, SB2_N)) { L("always-on hook: springboard write failed: off"); return -1; }
    jmp_at(j, PORIG, PSITE, SPRING2, HK[H_PP].nops);
    if (prw(PSITE, j, 8, 1)) { L("always-on hook: site write failed: off"); return -1; }
    L("always-on hook added (native calls with the phone closed: NCREQ 4)"); return 0;
}
static unsigned pp_mask(int ps) {   // HCORE, and H_PP when its site is ours with this build's springboard
    if (ps != 1) { if (ps < 0) L("always-on hook: its site has other code: left alone"); return HCORE; }
    uint8_t c[SB2_N]; if (prw(SPRING2, c, SB2_N, 0) || memcmp(c, g_sb2, SB2_N)) { L("always-on hook: the game's springboard is another build's: left as it is until a game restart"); return HCORE; }
    return HALL;
}
static unsigned pp_probe(int *site) {
    if (FB_LEONIDA_PROFILE) {
        // The loader checks this routine before attaching. Leave it to the game.
        *site = -1;
        return HCORE;
    }
    *site = pp_site();
    return pp_mask(*site);
}
// The app screen the earlier phoned had in TAB[3] (the app the phone shows, or showed last): matched with phoned/seen to
// the app's slug (onscr_match), which is made the active app again once it registers with this phoned. An older phoned
// (0.2.0) hands nothing over: FruitBasket's own update page stayed on screen with no active app here, so its values
// (Circle greyed while it installed) and page changes went nowhere and the phone was stuck in it
static uint8_t *g_onscr; static uint32_t g_onscrn;
static void onscr_keep(void) {
    free(g_onscr); g_onscr = NULL; g_onscrn = 0;
    uint8_t e[0x40]; uint64_t b = rq(BUF); if (rdw(NTAB) != 4 || !b || dr(TAB + 0x40 * 3, e, sizeof e)) return;
    uint32_t ns; uint64_t off; memcpy(&ns, e + 4, 4); memcpy(&off, e + 8, 8);
    if (!ns || ns > 512 * 1024 || !(g_onscr = malloc(ns))) return;
    if (dr(b + off, g_onscr, ns)) { free(g_onscr); g_onscr = NULL; return; }
    g_onscrn = ns;
}
static int adopt(void) {   // every site jumps to our springboards: an earlier phoned's hooks this session
    uint8_t cur[SB_N]; static int tries;
    if (prw(SPRING, cur, SB_N, 0)) return -1;
    onscr_keep();
    if (memcmp(cur, g_sb, SB_N)) { L("the game's hook springboards are another build's: this phoned's hooks wait for a game restart"); g_legacy = 1; stale_write(); return -2; }
    int ps; unsigned mask = pp_probe(&ps);
    unsigned upd = 0; int relayout = rdw(CTLVER) != CTL_LAYOUT;
    for (int h = 0; h < NHOOK; h++) if ((mask >> h & 1) && (relayout || !hook_same(h))) upd |= 1u << h;
    if (upd) {
        if (!hooks_drain(relayout ? mask : upd)) {
            L("hot update: a game thread was still inside the old code after 5 s (hooks %x off, the game's own code runs): %s", upd, ++tries < 3 ? "trying again" : "left off until the game restarts");
            if (tries < 3) return -1;
            g_legacy = 1; stale_write(); return -2; }
        tries = 0;
        if (relayout) { uint32_t was = rdw(CTLVER), sess = rdw(SESSION); L("control block layout %08x -> %08x: reset (every hook off)", was, CTL_LAYOUT); if (ctl_reset(sess ? sess : session_new())) return -1; }
        for (int h = 0; h < NHOOK; h++) if (upd >> h & 1) { if (hook_write(h)) { L("hot update: %s code write failed (left off)", HK[h].name); return -1; } L("hot update: %s code replaced while the game runs", HK[h].name); }
        usleep(SETTLE_US);
    }
    if (ps == 0 && !pp_add()) { mask |= 1u << H_PP; usleep(SETTLE_US); }
    g_hmask = mask;
    L("adopted the hooks of an earlier run: re-arming with this build's files");
    uint8_t tab[0x40 * NFILES]; file_table(tab);
    // a fresh allocation on the next load (the old buffer is leaked: a swap in flight may still be reading it)
    if (w32(NTAB, 0) || w32(READY, 0) || w32(ALLOC, TOTAL + APPAREA) || w64(BUF, 0) || w32(CLAIM, 0) || dw(TAB, tab, sizeof tab) || w32(NTAB, NFILES)) { L("re-arm failed"); return -1; }
    uint32_t prev = rdw(APPID);
    if (prev != HOST_ID) {        // an older single-app runtime ran in this session: drop its models and grid entry
        if (w32(GREQ, 0) || w32(GN, 0) || w32(AREQ, 0) || w64(AENT, 0) || w64(AENT2, 0) || w64(MENT, 0) || w64(MENT + 8, 0) || w64(MENT4, 0) || w64(MENT5, 0) || w64(MENT5 + 8, 0) || w32(APPID, HOST_ID)) return -1;
        L("took over from app %x: its models and grid entry are dropped", prev); }
    w32(GREQ, 0); w32(GN, 0);
    if (!rdw(SESSION)) w32(SESSION, session_new());
    if (hooks_on(g_hmask)) { L("hooks: could not turn them on"); return -1; }
    g_nt = 1; return 0;
}
static int install(void) {   // into one game session; 0 = hooks in (or adopted), -1 = retry, -2 = refused this session
    { int ok = game_build_ok(); if (ok < 0) return -1; if (!ok) return -2; }
    if (hooks_decode()) return -2;
    { int m = cp_module(); if (m < 0) return -1; if (!m) { L("the game module phoned's code goes in (at 0x801a0000) isn't the known build - off for this session"); return -2; } }
    uint8_t s[NHOOK][8], j[NHOOK][8], cur[SB_N]; int ours = 0, orig = 0;
    for (int h = 0; h < NCORE; h++) {
        jmp_at(j[h], HK[h].orig, HK[h].site, sb_entry(h), HK[h].nops);
        if (prw(HK[h].site, s[h], 8, 0)) return -1;
        ours += !memcmp(s[h], j[h], 8); orig += !memcmp(s[h], HK[h].orig, 8);
    }
    g_nt = 0; apps_unplace();
    if (ours == NCORE) return adopt();
    if (ours || orig != NCORE) {
        L("the game has hooks from an older FruitBasket (before 0.2.0: hooks at other addresses) or another payload (%d of %d sites ours, %d original): restart the game once", ours, NCORE, orig);
        g_legacy = 1; stale_write(); return -2; }
    // fresh: every site is original, so our areas are unreferenced: free, or earlier builds of our code
    if (prw(SPRING, cur, SB_N, 0) || !(allz(cur, SB_N) || !memcmp(cur, g_sb, SB_N))) { L("springboard area not free: off"); return -2; }
    for (int h = 0; h < NCORE; h++) if (!area_free(HK[h].code, g_hn[h], g_hc[h], HK[h].old)) { L("%s code area not free: off", HK[h].name); return -2; }
    if (!area_free(GCAVE, g_gn, g_gc, (const char *const[]){ "\x48\x83\xec\x08", 0 })) { L("grid code area not free: off"); return -2; }
    { uint8_t pre[0x40]; if (prw(CAVE - 0x40, pre, sizeof pre, 0) || !allz(pre, sizeof pre)) { L("load code area not free: off"); return -2; } }
    static const uint8_t z[0x20];
    { int p = ctl_place(); if (p) return p; }
    if (ctl_reset(session_new()) || dw(SBIN, z, sizeof z)) return -1;          // every hook off, no thread counted
    for (int h = 0; h < NCORE; h++) if (hook_write(h)) { L("%s code write failed", HK[h].name); return -1; }
    if (prw(SPRING, g_sb, SB_N, 1) || prw(SPRING, cur, SB_N, 0) || memcmp(cur, g_sb, SB_N)) { L("springboard write failed"); return -1; }
    int e = 0; for (int h = 0; h < NCORE; h++) e |= prw(HK[h].site, j[h], 8, 1);
    if (e) { L("hook site write failed: off (the sites written run the game's own code)"); return -2; }
    { int ps; g_hmask = pp_probe(&ps); if (ps == 0 && !pp_add()) g_hmask |= 1u << H_PP; }
    usleep(SETTLE_US);
    if (hooks_on(g_hmask)) { L("hooks: could not turn them on"); return -1; }   // (the retry adopts them)
    g_nt = 1; L("hooks in (springboards %s, layout %08x): %d framework files, %u bytes to allocate", SB_ID, CTL_LAYOUT, NFILES, TOTAL + APPAREA);
    return 0;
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
static void uninstall(void) {   // every hook off (the game's own code runs); the springboards stay for the next phoned
    L(hooks_drain(g_hmask) ? "hooks off" : "hooks off (a game thread was still inside one)");
}
// the game keeps the first screen of a name it showed this session: a different build of it (an update) later made it
// exit (0x8b). Per game: the build each app showed first and its latest bytes; a later build is shown those until a restart
static void stale_write(void);
static struct seen { char slug[24]; uint32_t build, ssize; int npages; uint32_t poff[PH_MAXPAGES], psz[PH_MAXPAGES]; uint8_t *screen; } g_seen[PH_MAXAPPS];
// phoned/seen: g_seen for this game session (SESSION in the control block), so a phoned that takes over mid-game keeps
// showing the screen builds the game already showed (another build of one made the game exit)
#define SEENF PDIR "/seen"
static uint32_t g_session;
static void seen_save(void) {
    if (!g_session) return;
    FILE *f = fopen(SEENF ".new", "wb"); if (!f) return;
    uint32_t hs = offsetof(struct seen, screen); fwrite("FBSEEN1", 8, 1, f); fwrite(&g_session, 4, 1, f); fwrite(&hs, 4, 1, f);
    for (int i = 0; i < PH_MAXAPPS; i++) if (g_seen[i].screen) { fwrite(&g_seen[i], hs, 1, f); fwrite(g_seen[i].screen, g_seen[i].ssize, 1, f); }
    fclose(f); rename(SEENF ".new", SEENF);
}
static void seen_load(void) {   // after install: this session's id; the screens an earlier phoned saw the game show in it
    g_session = rdw(SESSION); if (!g_session) return;
    size_t n = 0; char *b = fb_slurp(SEENF, 64 << 20, &n); uint32_t hs = offsetof(struct seen, screen);
    if (!b || n < 16 || memcmp(b, "FBSEEN1", 8) || *(uint32_t *)(b + 8) != g_session || *(uint32_t *)(b + 12) != hs) { free(b); return; }
    size_t o = 16; int k = 0;
    while (k < PH_MAXAPPS && o + hs <= n) {
        struct seen e; memcpy(&e, b + o, hs); o += hs; if (e.ssize > n - o) break;
        if (!(e.screen = malloc(e.ssize))) break; memcpy(e.screen, b + o, e.ssize); o += e.ssize; free(g_seen[k].screen); g_seen[k++] = e; }
    free(b); if (k) L("%d app screen build(s) the game already showed this session (from the phoned before)", k);
}
static void seen_reset(void) {   // a new game: nothing shown yet, apps kept on an old build get their own screen back
    for (int i = 0; i < PH_MAXAPPS; i++) free(g_seen[i].screen); memset(g_seen, 0, sizeof g_seen); g_session = 0; g_legacy = 0;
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
    if (s && s->build != a->build && a->tagged) L("app %s: a new build this session (its own root name: shown at once)", a->slug);
    else if (s && s->build != a->build) {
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
    seen_save();
}
// app screens: copied into the app area once per buffer; the dev-app screen entry (TAB[3]) points at the active app's
// The app area is append-only: the game may still read a screen it parsed, so placed bytes are never overwritten. Each
// new build of an app (its own root name) takes new room, so a few updates in one session filled it ("app area full",
// a blank app until the game restarted). When the screens of the apps registered now still fit, a full area moves to a
// new buffer instead: the next file load allocates it, as when a phoned takes over (adopt), and the screens are placed
// in it again as they are shown. The old buffer is left as it is (never freed: whatever the game still reads in it
// stays valid), so each move costs the game TOTAL + APPAREA of heap.
static int g_rollreq, g_rolls;
static int place_screen(struct app *a) {
    uint64_t b = rq(BUF); if (!b || !a->ready) return -1;
    if (a->sbuf == b) return 0;
    seen_check(a);
    if (g_abump + a->ssize > TOTAL + APPAREA) {
        uint64_t live = (a->ssize + 63) & ~63ull;   // the screens of the apps registered now: what a new buffer would hold
        for (int k = 0; k < PH_MAXAPPS; k++) if (A[k].used && A[k].ready && &A[k] != a) live += (A[k].ssize + 63) & ~63ull;
        if (live <= APPAREA) {
            if (!g_rollreq) { g_rollreq = 1; L("app area full: %s needs %u bytes, %lu left (old builds' screens hold the rest): moving to a new buffer", a->slug, a->ssize, (unsigned long)(TOTAL + APPAREA - g_abump)); }
        } else if (a->full_buf != b) { a->full_buf = b; L("app area full: the apps' screens together (%lu bytes) are more than it holds: %s not shown", (unsigned long)live, a->slug); }
        return -1;
    }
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
static int area_roll(void) {   // a new buffer on the next file load (place_screen); 0 = asked for
    uint8_t tab[0x40 * NFILES]; file_table(tab);
    if (w32(NTAB, 0) || w32(READY, 0) || w32(ALLOC, TOTAL + APPAREA) || w64(BUF, 0) || w32(CLAIM, 0) || dw(TAB, tab, sizeof tab) || w32(NTAB, NFILES)) { L("app area: moving to a new buffer failed"); return -1; }
    apps_unplace(); g_tab3 = -2; g_armed = -1; g_rolls++;
    L("app area: a new buffer comes with the next file load (move %d this game; the old one stays as it is)", g_rolls); return 0;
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
static int g_ust[NMODEL]; static double g_ut[NMODEL];   // models 1..6: 0 idle, 2 allocating, 4 ready, 9 failed
// A request the cave hasn't taken yet (AREQ still 1 or 5) is not a failure: the cave runs on the script thread, which
// can be quiet for a while as the game starts (it was, for over 10 s: no apps that session). Failures before a model's
// name is registered are retried (MRETRY times, MRETRY_S apart); after that a name can't be registered again.
#define MRETRY 5
#define MRETRY_S 5.0
static int g_mlost; static int g_mretry, g_mcan, g_uretry[NMODEL], g_ucan[NMODEL], g_gretry; static double g_gfail;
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
static const char *const MNAME[NMODEL] = {MODEL0, MODEL1, MODEL2, MODEL3, MODEL4, MODEL5, MODEL6};
static uint64_t ment(int k) { return k == 0 ? AENT : k == 1 ? AENT2 : k >= 4 ? MENT4 + (k - 4) * 8 : MENT + (k - 2) * 8; }   // handle-entry cell of model k
static void ui_tick(double t) {            // models 1..6 (one at a time), once model 0 is registered
    if (g_gbusy || g_mstate != 4 || !g_mreg) return;
    for (int k = 1; k < NMODEL; k++) {
        if (g_ust[k] == 9 && g_ucan[k] && g_uretry[k] < MRETRY && t - g_ut[k] > MRETRY_S && rdw(AREQ) == 9) {
            g_uretry[k]++; g_ucan[k] = 0; g_ust[k] = 0; L("model: %s retrying (%d of %d)", MNAME[k], g_uretry[k], MRETRY); }
        if (g_ust[k] == 4 || g_ust[k] == 9) continue;
        if (g_ust[k] == 0) {
            if (rdw(APPID) == HOST_ID && ent_ok(rq(ment(k)))) { g_ust[k] = 4; sync_reset(); L("model: adopted %s", MNAME[k]); return; }
            if (rdw(AREQ) != 9 || rdw(WREQ) || rdw(TREQ)) return;
            uint64_t init[4] = {0, 0, 0, 0};
            uint64_t slot = k == 1 ? AENT2 + 8 : k >= 5 ? MSLOT5 + (k - 5) * 8 : MSLOT + (k - 2) * 8;   // (AENT2 + 8 = HSLOT2)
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
        for (int k = 1; k < NMODEL; k++) if (g_ust[k] == 4 && !ent_ok(rq(ment(k)))) { L("model: %s gone", MNAME[k]); w64(ment(k), 0); g_ust[k] = 9; } }
}
static int live(void) { return g_mstate == 4 && g_mreg && g_ust[1] == 4; }
static int mready(int m) { return m < 2 ? live() : live() && g_ust[m] == 4; }

// ---- the values: ints/texts 0..3 = PhoneApp, PhoneAppUI (the active app's + focus flag and name),
//      4..7 = PhoneCard, PhoneCardUI (the card app's: progress, max, glyph + 1, art + 1 / title, subtitle, name, -);
//      8, 9 = PhoneNav (the active app's page: single-screen apps show the panel of that page; the focus page);
//      10..13 = PhoneExt, PhoneExt2 (int 10: the page again (ui.PAGE2: a second value to bind pages to, as the game
//      takes 32 bindings per value); the rest: app ints 4..6, texts 6..9).
//      value i is model i / 2 at offset (ints) 8 / 0x18, (texts) 0x10 / 0x20. Sent when the cave is idle.
#define NV (2 * NMODEL)
#define VMOD(i) ((i) >> 1)
#define ISLOT(i) ((i) < 3 ? (i) : (i) == 3 ? 9 : (i) + 7)   // app int i -> value slot (int 3: PhoneNav's second int; 4..6: 11..13)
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
        static int next;                    // up to two models per request, the same game frame (round robin, so a
        int sel[2], cnt = 0, idx[2][2], ni[2];    // model written every frame never starves the others)
        uint64_t wl[2][4]; memset(wl, 0, sizeof wl);
        // the page (model 4) and its copy (model 5) in the same frame: a page shown by one and hidden by the other
        // would flash for a frame
        int pg = mready(4) && mready(5) && ((g_iset[8] && !g_isent[8]) || (g_iset[10] && !g_isent[10]));
        for (int j = 0; j < NMODEL + 2 && cnt < 2; j++) { int m = pg ? (j == 0 ? 4 : j == 1 ? 5 : -1) : j < NMODEL ? (next + j) % NMODEL : -1;
            if (m < 0 || !mready(m)) continue;
            int n = 0;
            for (int i = 2 * m; i < 2 * m + 2; i++) if (g_iset[i] && !g_isent[i]) {
                wl[cnt][n * 2] = IOFF(i); wl[cnt][n * 2 + 1] = (uint64_t)(uint32_t)g_iv[i]; idx[cnt][n++] = i; }
            if (!n) continue;
            sel[cnt] = m; ni[cnt++] = n;
        }
        if (cnt && !w32(WSEL, sel[0]) && !dw(WLIST, wl[0], sizeof wl[0]) &&
            (cnt < 2 || (!w32(WSEL2, sel[1]) && !dw(WLIST2, wl[1], sizeof wl[1]))) && !w32(WN2, cnt - 1) && !w32(WREQ, 1)) {
            for (int c = 0; c < cnt; c++) for (int k = 0; k < ni[c]; k++) g_isent[idx[c][k]] = 1;
            if (!pg) next = (sel[cnt - 1] + 1) % NMODEL;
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
static int g_picnow;                       // a picture pass now, not in up to 0.5 s
static void set_active(int k) {            // app k's values become the shared ones (its screen opens next)
    if (k == g_active) return;
    g_active = k; g_picnow = 1;           // (its pictures: painted over another app's in the same texture right away)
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
static int live_page_visible(const struct app *a) {
    return a->live_picture && a->ready && !a->stale && live() && g_inapp && g_active >= 0 && g_active < PH_MAXAPPS &&
           a == &A[g_active] && g_vpage == a->live_page && !legacy_video_blocked(a);
}
static void reply(struct app *a, const struct sockaddr_in *to, int type, const char *slug, uint32_t token) {
    struct ph_ack m; memset(&m, 0, sizeof m);
    m.h.type = type; m.h.ver = PH_VER; m.h.len = sizeof m; m.h.token = token; strncpy(m.h.slug, slug, sizeof m.h.slug - 1);
    m.caps = PH_CAP_EXT; m.game = g_pid > 0 ? g_pid : 0;
    if (a) { m.app_id = a->id; m.have_screen = a->ready; for (int i = 0; i < a->npics; i++) if (a->pic[i].done) m.pics |= 1u << i; m.live = live() && gobj_of(a->id) != NULL; m.focused = g_focus == 1 && g_active == (int)(a - A); }
    if (a && a->live_picture) {
        if (a->legacy_video) m.open = legacy_video_caps(a, live_page_visible(a));
        else {
            m.caps |= PH_CAP_LIVE_PAGE | PH_CAP_PAD;
            if (live_page_visible(a)) m.caps |= PH_CAP_LIVE_VISIBLE;
        }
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
static int pic_painted_by_other(const struct pic *p, const uint8_t first[16]) {   // what is in the texture now is another app's image?
    for (int k = 0; k < PH_MAXAPPS; k++) for (int i = 0; A[k].used && i < A[k].npics; i++) { const struct pic *q = &A[k].pic[i];
        if (q != p && q->key == p->key && q->data && !memcmp(first, q->live_pixels ? q->live_pixels : q->data, 16)) return 1; }
    return 0;
}
static int tex_taken(uint64_t tex, const struct pic *self) {   // painted (or claimed) by a picture in another texture name?
    for (int k = 0; k < PH_MAXAPPS; k++) for (int i = 0; A[k].used && i < A[k].npics; i++) { const struct pic *q = &A[k].pic[i]; if (q != self && q->key != self->key && q->tex == tex && q->mem) return 1; }
    return 0;
}
// A write that fails part-way leaves part of our image: painted is cleared before it and set only after a good one,
// and the picture is painted again on the next pass (repaint). pics_release puts the game's pixels back only if the
// texture still maps the memory we painted and holds exactly what we last wrote: the game may have reused it
// (another image, a reload) - restoring then would overwrite the game's own pixels. (Bentley734, PR #4)
static int pic_paint(struct pic *p, uint64_t mem) {
    p->painted[0] = 0;
    int rc = dw(mem, p->data, p->size);
    p->repaint = rc != 0;
    if (!rc) { struct sha256 h; sha256_init(&h); sha256_update(&h, p->data, p->size); sha256_hex(&h, p->painted); }
    return rc;
}
static int pic_restore_matches(const struct pic *p) {
    const uint8_t *pixels = p->live_pixels;
    uint64_t mem;
    if ((!pixels && !p->painted[0]) || !p->mem || tex_find(p) != p->owned || !tex_check(p->owned, p, &mem) || mem != p->mem) return 0;
    struct sha256 h; sha256_init(&h); static uint8_t b[4096]; char cur[65];
    for (uint32_t off = 0; off < p->size; ) {
        uint32_t n = p->size - off < sizeof b ? p->size - off : (uint32_t)sizeof b;
        if (dr(mem + off, b, n)) return 0;
        if (pixels) { if (memcmp(b, pixels + off, n)) return 0; }
        else sha256_update(&h, b, n);
        off += n;
    }
    sha256_hex(&h, cur);
    return (pixels || !strcmp(cur, p->painted)) && tex_find(p) == p->owned && tex_check(p->owned, p, &mem) && mem == p->mem;
}
#define REPAINT_S 5.0
#define REPAINT_MAX 6
static void pic_tick(int k, int i) {        // one picture: find its texture, paint it, keep it painted
    struct pic *p = &A[k].pic[i]; uint64_t mem = 0;
    if (!p->done) return;
    if (legacy_video_icon_slot(&A[k], (unsigned)i) && legacy_video_blocked(&A[k])) {
        if (p->orig && pic_restore_matches(p)) dw(p->mem, p->orig, p->size);
        free(p->live_pixels); p->live_pixels = NULL;
        p->live_pending = p->live_blocked = p->repaint = 0;
        p->tex = p->mem = p->owned = 0; p->painted[0] = 0;
        return;
    }
    if (p->live_pixels) {
        // The live writer owns the current pixels. A new allocation may be
        // initialized by the normal static path; never repaint the old one.
        uint64_t tex = tex_find(p);
        if (!tex || !tex_check(tex, p, &mem) || (tex == p->owned && mem == p->mem)) return;
        free(p->live_pixels); p->live_pixels = NULL; p->live_blocked = 0;
        p->painted[0] = 0; p->owned = p->mem = 0; p->tex = tex;
    }
    if (!p->tex || !tex_check(p->tex, p, &mem)) { p->tex = tex_find(p); if (!p->tex || !tex_check(p->tex, p, &mem)) { p->tex = 0; return; } }
    if (!pic_shared(p->key) && tex_taken(p->tex, p)) {   // another name resolving to a texture an app already paints (the game's fallback for a missing one)
        if (!p->clash) { p->clash = 1; L("picture %d of %s: texture %lx (key %016lx) already painted by another picture: skipped", i, A[k].slug, (unsigned long)p->tex, (unsigned long)p->key); }
        p->tex = 0; return; }
    // several apps with a picture in this texture: one paints it, the others leave it (p->mem 0) until it is theirs.
    // A shared one (the credits' logos, the same image in every app): the lowest app slot with it (two apps whose logo
    // builds differed - FruityFish's own SDK copy - repainted it in turn ~4 times a second for hours). Any other (two
    // apps' builds picked the same picture.POOL texture): the app on screen, else whichever painted it last, else the
    // lowest slot - so each app shows its own image, and going back to the home screen repaints nothing
    struct pic *o = NULL; int shared = pic_shared(p->key);
    for (int j = 0; j < PH_MAXAPPS; j++) if (A[j].used && j != k) for (int q = 0; q < A[j].npics; q++) {
        struct pic *r = &A[j].pic[q];
        if (r->key != p->key || !r->done) continue;
        int yield = shared ? j < k
                  : k == g_active ? 0                              // on screen: ours
                  : j == g_active ? 1                              // the other app is on screen: theirs
                  : r->mem ? !p->mem || j < k                      // neither: whoever paints it now keeps it
                  : !p->mem && j < k;
        if (yield) { p->mem = 0; p->painted[0] = 0; return; }
        o = r; }
    if (mem != p->mem) {                // new (or the game reloaded it): keep the original pixels, then ours
        uint8_t first[16];
        if (dr(mem, first, 16)) return;
        p->nre = 0; p->tre = 0;
        // the original pixels, once (the same texture after a reload; a shared one's come from the app before:
        // what is there now may be that app's logo)
        if (!p->orig && memcmp(first, p->data, 16) && !(o && pic_painted_by_other(p, first)) && (p->orig = malloc(p->size)) && dr(mem, p->orig, p->size)) { free(p->orig); p->orig = NULL; }
        if (!tex_check(p->tex, p, &mem)) return;   // re-validated right before the write
        int rc = pic_paint(p, mem); p->mem = mem; p->owned = p->tex;
        L("picture %d of %s -> texture %lx (%ux%u) pixels %lx: rc %d", i, A[k].slug, (unsigned long)p->tex, p->w, p->h, (unsigned long)mem, rc);
        return;
    }
    // our pixels overwritten while the texture still points at the same memory: the game re-uploaded it (paint again),
    // or that memory went to something else (a stale texture while the map streams): writing there corrupts it. So at
    // most once per REPAINT_S, and never again after REPAINT_MAX in a row at this address
    uint8_t a[16], b[16]; uint32_t mid = p->size / 2 & ~15u; double now = phone_now();
    if (p->nre >= REPAINT_MAX || now - p->tre < REPAINT_S) return;
    if (!p->repaint && (dr(mem, a, 16) || dr(mem + mid, b, 16))) return;
    if ((p->repaint || memcmp(a, p->data, 16) || memcmp(b, p->data + mid, 16)) && tex_check(p->tex, p, &mem) && mem == p->mem) {
        p->tre = now;
        if (++p->nre == REPAINT_MAX) { L("picture %d of %s: its texture keeps changing under it: not painted again at %lx", i, A[k].slug, (unsigned long)mem); return; }
        L("picture %d of %s painted again (rc %d)", i, A[k].slug, pic_paint(p, mem));
    }
}
static void pics_tick(double t) {          // every 0.5 s a pass over every picture, spread over loop passes (3 ms each) so the
    static double tl; static int cur = -1;   // value writes are never held up behind it
    if (g_pid < 0) return;
    if (cur < 0) { if (t - tl < 0.5 && !g_picnow) return; tl = t; cur = 0; g_picnow = 0;
        { static double t0; if (!t0) t0 = t; if (t - t0 > 20 && live()) tex_probe(); } }
    double t1 = phone_now();
    for (; cur < PH_MAXAPPS * PH_MAXPICS; cur++) {
        int k = cur / PH_MAXPICS, i = cur % PH_MAXPICS;
        if (!A[k].used || i >= A[k].npics) continue;
        if (phone_now() - t1 > 0.003) return;
        pic_tick(k, i);
    }
    cur = -1;
}
static void pics_release(struct app *a) {  // the textures' own pixels back
    for (int i = 0; i < a->npics; i++) { struct pic *p = &a->pic[i];
        struct pic *o = pic_other(p->key, a);
        if (o) { if (!o->orig) { o->orig = p->orig; p->orig = NULL; } }   // another app's picture takes the texture next
        else if (g_pid > 0 && p->orig && p->owned && p->mem) {
            if (pic_restore_matches(p)) L("picture %d of %s: texture restored (rc %d)", i, a->slug, dw(p->mem, p->orig, p->size));
            else L("picture %d of %s: not restored (the texture isn't ours any more)", i, a->slug);
        }
        free(p->data); free(p->got); free(p->orig); free(p->stage); free(p->live_frame); free(p->live_pixels); }
    a->npics = 0;
}
static void launch_note(const char *slug, int stopped);

static int live_write_piece(const struct pic *p, size_t off, size_t size,
                            const uint8_t *next, const uint8_t *expected) {
    _Alignas(4096) uint8_t current[4096];
    uint64_t mem = 0;
    if (!tex_check(p->owned, p, &mem) || mem != p->mem ||
        dr(mem + off, current, size) || memcmp(current, expected + off, size)) return -1;
    return dw(mem + off, next + off, size);
}

// Live pictures retain a copy of the last complete frame. Verify the current
// texture and each changed range, and undo completed writes on failure.
static int live_write(const struct pic *p, const uint8_t *next) {
    const uint8_t *expected = p->live_pixels;
    if (tex_find(p) != p->owned || tex_taken(p->owned, p) ||
        !fb_copy_range_ok(p->mem, (uintptr_t)next, p->size) ||
        !fb_copy_range_ok(p->mem, (uintptr_t)expected, p->size)) return -1;
    size_t off = 0;
    for (; off < p->size; ) {
        size_t n = fb_copy_piece(p->mem + off, (uintptr_t)(next + off), p->size - off);
        if (memcmp(next + off, expected + off, n) && live_write_piece(p, off, n, next, expected)) break;
        off += n;
    }
    if (off == p->size) return 0;
    if (tex_find(p) != p->owned) return -1;
    for (size_t pos = 0; pos < off; ) {
        size_t n = fb_copy_piece(p->mem + pos, (uintptr_t)(next + pos), off - pos);
        if (memcmp(next + pos, expected + pos, n)) live_write_piece(p, pos, n, expected, next);
        pos += n;
    }
    return -1;
}

static void live_picture_tick(double now) {
    for (int k = 0; k < PH_MAXAPPS; k++) {
        struct app *a = &A[k];
        if (!a->used || !a->live_picture) continue;
        struct pic *p = &a->pic[0];
        int visible = live_page_visible(a);
        if (visible != a->live_visible) {
            a->live_visible = visible;
            reply(a, &a->addr, PH_ACK, a->slug, a->token);
            if (!visible) {
                p->live_due = 0;
                p->live_pending = 0;
                if (p->gen) p->ngot = p->size / PH_CHUNK; // drop a partial generation across page switches
                if (p->live_pixels) {
                    if (pic_restore_matches(p) && !live_write(p, p->data)) {
                        free(p->live_pixels); p->live_pixels = NULL; p->live_blocked = 0;
                    } else p->live_blocked = 1;
                }
            }
        }
        if (!visible || !p->live_pending || p->live_blocked || now < p->live_due) continue;
        p->live_due = now + legacy_video_interval(a);
        if (!p->live_pixels) {
            if (!p->mem) pic_tick(k, 0);
            if (!pic_restore_matches(p)) continue;
            p->live_pixels = malloc(p->size);
            if (!p->live_pixels) continue;
            memcpy(p->live_pixels, p->data, p->size);
        }
        p->live_pending = 0;
        if (live_write(p, p->live_frame)) {
            p->live_blocked = 1;
            L("app %s: stopped live picture updates because its texture changed", a->slug);
        } else memcpy(p->live_pixels, p->live_frame, p->size);
    }
}

static double live_now(void) {
    struct timespec ts;
    return clock_gettime(CLOCK_MONOTONIC, &ts) == 0 ? ts.tv_sec + ts.tv_nsec / 1e9 : phone_now();
}

static void live_pictures_reset(void) {
    for (int k = 0; k < PH_MAXAPPS; k++) {
        struct app *a = &A[k];
        if (!a->used || !a->live_picture) continue;
        struct pic *p = &a->pic[0];
        a->live_visible = 0;
        free(p->orig); free(p->live_pixels); p->orig = p->live_pixels = NULL;
        p->tex = p->mem = p->owned = 0; p->painted[0] = 0;
        p->gen = p->clash = p->live_pending = p->live_blocked = 0;
        p->live_due = 0;
        if (!p->done) { p->ngot = 0; memset(p->got, 0, p->size / PH_CHUNK); }
    }
}

// the app on screen restarted (e.g. FruitBasket reinstalling itself): its old screen stays shown, so when it is back it
// is the active app again (else page changes and Circle went nowhere and the phone was stuck on that page)
static char g_was[24]; static double g_wast;
static int g_wasto;   // g_was came from a takeover: the screen is ours again too
static void onscr_match(void) {   // after seen_load: whose screen was it
    if (!g_onscr) return;
    for (int i = 0; i < PH_MAXAPPS; i++) { struct seen *e = &g_seen[i];
        if (!e->screen || e->npages < 1 || e->psz[0] != g_onscrn || e->poff[0] + e->psz[0] > e->ssize || memcmp(e->screen + e->poff[0], g_onscr, g_onscrn)) continue;
        memcpy(g_was, e->slug, sizeof g_was); g_was[sizeof g_was - 1] = 0; g_wast = phone_now(); g_wasto = 1;
        L("app %s had the phone's app screen when this phoned took over: it is the active app again once it registers", g_was); break; }
    free(g_onscr); g_onscr = NULL; g_onscrn = 0;
}
// phoned/ids: "<slug>\t<id>" a line, every app's last id: an app gets its id again (a phoned taking over mid-game: the
// game's open screen and home grid keep the ids they were given). Kept across restarts; best effort (the slot taken)
#define IDSF PDIR "/ids"
static struct { char slug[24]; uint32_t id; } g_ids[32]; static int g_nids;
static void ids_load(void) {
    size_t n = 0; char *b = fb_slurp(IDSF, 8192, &n); if (!b) return;
    for (char *l = b, *nl; l && *l && g_nids < 32; l = nl) { nl = strchr(l, '\n'); if (nl) *nl++ = 0;
        char *tb = strchr(l, '\t'); if (!tb) continue; *tb = 0;
        if (!*l || strlen(l) >= sizeof g_ids[0].slug) continue;
        strcpy(g_ids[g_nids].slug, l); g_ids[g_nids++].id = (uint32_t)strtoul(tb + 1, NULL, 16); }
    free(b);
}
static int ids_slot(const char *slug, unsigned glyph) {   // the free slot that gives slug its last id; else a free slot no other app had
    for (int i = 0; i < g_nids; i++) if (!strcmp(g_ids[i].slug, slug)) { uint32_t id = g_ids[i].id;
        if (id >= 0x1000 && (id - 0x1000) / 0x40 == glyph && (id - 0x1000) % 0x40 < PH_MAXAPPS && !A[(id - 0x1000) % 0x40].used) return (int)((id - 0x1000) % 0x40);
        break; }
    for (int k = 0; k < PH_MAXAPPS; k++) { if (A[k].used) continue; int other = 0;
        for (int i = 0; i < g_nids; i++) if (strcmp(g_ids[i].slug, slug) && g_ids[i].id >= 0x1000 && (g_ids[i].id - 0x1000) % 0x40 == (uint32_t)k) other = 1;
        if (!other) return k; }
    return -1;
}
static void ids_note(const char *slug, uint32_t id) {
    int i = 0; while (i < g_nids && strcmp(g_ids[i].slug, slug)) i++;
    if (i < g_nids && g_ids[i].id == id) return;
    if (i == g_nids) { if (g_nids == 32) return; g_nids++; strncpy(g_ids[i].slug, slug, sizeof g_ids[i].slug - 1); }
    g_ids[i].id = id;
    char b[32 * 40]; int n = 0; for (int j = 0; j < g_nids; j++) n += snprintf(b + n, sizeof b - n, "%s\t%x\n", g_ids[j].slug, g_ids[j].id);
    fb_put(IDSF, b, (size_t)n);
}
static void vpage_force(void);
// phoned/apps: the apps registered now, "<slug>\t<name>\t<version>" a line (FruitBasket's Installed lists those with no install
// folder too: an app sent straight to the ELF loader). Rewritten when the list changes.
static int g_appsdirty = 1;
static void apps_write(void) {
    if (!g_appsdirty) return; g_appsdirty = 0;
    char b[PH_MAXAPPS * 128]; int n = 0;   // (a line: at most 24 + 48 + 16 + 3)
    for (int k = 0; k < PH_MAXAPPS; k++) if (A[k].used) n += snprintf(b + n, sizeof b - n, "%s\t%s\t%s\n", A[k].slug, A[k].name, A[k].version);
    if (fb_put(PDIR "/apps", b, (size_t)n)) g_appsdirty = 1;
}
// An app registering again (a restart, its Needs screen, an update) while it is shown: the new registration is staged
// here and replaces it in place once its screen is complete. Dropping it first took its tile off the phone and its
// screen entry away for a moment; with the phone opening right then the game crashed (FruityMusic's radio restarting,
// and FruitBasket's own updates before)
static struct app g_stage[PH_MAXAPPS];
static void stage_free(struct app *s) {
    if (!s->used) return;
    for (int i = 0; i < s->npics; i++) { struct pic *p = &s->pic[i]; free(p->data); free(p->got); free(p->orig); free(p->stage); free(p->live_frame); free(p->live_pixels); }
    free(s->screen); free(s->own); free(s->got); memset(s, 0, sizeof *s);
}
static void pics_release(struct app *a);
static void set_active(int k);
static void screen_switch(int k);
static void stage_swap(int k) {   // the staged registration replaces app k: same slot, same tile, its screen shown next
    struct app *o = &A[k], *s = &g_stage[k];
    for (int i = 0; i < o->npics; i++) for (int j = 0; j < s->npics; j++)   // a texture both builds use: the new picture takes it (and its original pixels)
        if (s->pic[j].key == o->pic[i].key && !s->pic[j].orig) { s->pic[j].orig = o->pic[i].orig; o->pic[i].orig = NULL; break; }
    pics_release(o);
    int act = g_active == k, tab = g_tab3 >= 0 && g_tab3 / 16 == k;
    free(o->screen); free(o->own); free(o->got);
    *o = *s; memset(s, 0, sizeof *s);
    g_appsdirty = 1; g_gdirty = 1;
    L("app %s: its new registration is complete: it replaces the old one in place", o->slug);
    if (act) { int pg = g_vpage; g_active = -1; set_active(k); g_vpage = pg; vpage_force(); }
    if (tab) { g_tab3 = -2; screen_switch(k); }
    card_update();
}
static void app_drop(int k, const char *why) {
    struct app *a = &A[k]; if (!a->used) return;
    g_appsdirty = 1;
    char a_slug[24]; memcpy(a_slug, a->slug, sizeof a_slug);
    L("app %s removed (%s)", a->slug, why); launch_note(a->slug, !strcmp(why, "stopped"));
    pics_release(a); stage_free(&g_stage[k]);
    free(a->screen); free(a->own); free(a->got); memset(a, 0, sizeof *a);
    if (g_active == k) { g_active = -1; g_focus = 0; set_int(3, 0); memcpy(g_was, a_slug, sizeof g_was); g_wast = phone_now(); }
    if (g_tab3 >= 0 && g_tab3 / 16 == k) screen_switch(-1);
    g_gdirty = 1; card_update();
}
static void vpage_set(int n, const char *why);
static struct app *app_find(const char *slug) { for (int k = 0; k < PH_MAXAPPS; k++) if (A[k].used && !strncmp(A[k].slug, slug, 24)) return &A[k]; return NULL; }
static int picture_generation_newer(uint8_t next, uint8_t previous) {
    return next && (!previous || (next != previous && (next + 255u - previous) % 255u <= 127u));
}
static int live_bc7_valid(const uint8_t *pixels, size_t size) {
    for (size_t i = 0; i < size; i += 16) if ((pixels[i] & 0x7f) != 0x40) return 0;
    return 1;
}
static void pic_chunk(struct app *a, const struct ph_pic *mp, ssize_t n) {   // a piece of one of the app's pictures
    if (n >= (ssize_t)offsetof(struct ph_pic, data) && mp->idx < a->npics && ph_pic_chunk_valid(mp, (size_t)n, a->pic[mp->idx].size)) {
                struct pic *p = &a->pic[mp->idx]; uint32_t nch = (p->size + PH_CHUNK - 1) / PH_CHUNK;
                int live_slot = mp->idx == 0 && a->live_picture;
                if (live_slot && ((mp->gen && (!live_page_visible(a) || !p->done)) ||
                    (!mp->gen && p->done) || (p->done && mp->gen != p->gen && !picture_generation_newer(mp->gen, p->gen)))) return;
                if (mp->gen != p->gen) {    // new pixels (phone_picture): into a staging copy, the old ones stay painted meanwhile
                    p->gen = mp->gen; memset(p->got, 0, nch); p->ngot = 0;
                }
                if (p->done && !p->stage && p->ngot < nch) p->stage = malloc(p->size);
                uint8_t *dst = p->done ? p->stage : p->data;
                if (dst && p->ngot < nch) {
                    memcpy(dst + mp->off, mp->data, mp->n);
                    if (!p->got[mp->off / PH_CHUNK]) { p->got[mp->off / PH_CHUNK] = 1; p->ngot++; }
                    if (p->ngot != nch) return;
                    if (live_slot && !live_bc7_valid(dst, p->size)) { if (!p->done) { memset(p->got, 0, nch); p->ngot = 0; } return; }
                    if (!p->done) { p->done = 1; L("app %s: picture %d complete (%u bytes)", a->slug, mp->idx, p->size); }
                    else if (live_slot) { uint8_t *prev = p->live_frame; p->live_frame = p->stage; p->stage = prev; p->live_pending = 1; }
                    else { memcpy(p->data, p->stage, p->size); free(p->stage); p->stage = NULL; p->mem = 0; }   // painted on the next tick
                } }
}
// ---- code space for payloads (fbcode.h, PH_CODE): blocks of the free end of a game module's code ----
// The eboot's code padding (0x93692dc..0x936c000) is where every code mod of the game goes, each at places of its own
// choosing (VI-Patch, frame generation, phoned, apps): nobody can hand out space there. The module mapped at 0x801a0000
// (its code ends at 0x805ac04e, its code mapping at 0x805b0000) has 16 KB of zeros no mod uses; rel32 reaches it from
// eboot code above 0x5b0000. Blocks: 64-aligned, 64 apart, ud2 until their owner writes them, a ledger per game process
// (<PDIR>/code, so a phoned taking over keeps it). Nothing is freed until the game closes; the same tag gets its block back.
static struct { char tag[32]; uint64_t at; uint32_t len; } g_cp[CP_N];
static int g_cpn, g_cpok; static pid_t g_cppid = -1;
static uint8_t g_cpimg[CP_HI - CP_LO], g_cpknown[CP_HI - CP_LO];   // cp_write: what phoned last wrote there for this game (lost when phoned restarts: old bytes then)
#define DP_SIZE 0x10000u
static struct { char tag[32]; uint64_t at; uint32_t len; } g_dp[CP_N];
static int g_dpn; static uint64_t g_dpbase; static pid_t g_dppid = -1;
static void dp_load(void);
static void cp_save(void) {
    if (g_cppid == g_pid && g_dppid != g_pid) dp_load();   // keep unread data entries before replacing the ledger
    FILE *f = fopen(CODEF ".new", "w"); if (!f) return;
    fprintf(f, "pid %d\n", (int)g_cppid); for (int i = 0; i < g_cpn; i++) fprintf(f, "%lx %u %s\n", (unsigned long)g_cp[i].at, g_cp[i].len, g_cp[i].tag);
    if (g_dppid == g_cppid) {   // the data space's (dp_*), when it belongs to this game
        if (g_dpbase) fprintf(f, "D %lx %u\n", (unsigned long)g_dpbase, DP_SIZE);
        for (int i = 0; i < g_dpn; i++) fprintf(f, "d %lx %u %s\n", (unsigned long)g_dp[i].at, g_dp[i].len, g_dp[i].tag);
    }
    fclose(f); rename(CODEF ".new", CODEF);
}
static int cp_used(uint64_t a, uint64_t b) { for (int i = 0; i < g_cpn; i++) if (a < g_cp[i].at + g_cp[i].len + 64 && g_cp[i].at < b + 64) return 1; return 0; }
static int cp_session(void) {   // the ledger of this game process: 1 = the pool can be used
    if (g_cppid == g_pid) return g_cpok;
    int mod = cp_module(); if (mod < 0) return 0;   // (not loaded yet: asked again)
    g_cppid = g_pid; g_cpn = 0; g_cpok = 0; memset(g_cpknown, 0, sizeof g_cpknown);
    if (!mod) { L("code space: the game module's code isn't the known build: none to hand out"); return 0; }
    g_cpok = 1;
    char *b = fb_slurp(CODEF, 16384, NULL); int pid = -1;
    if (b && sscanf(b, "pid %d", &pid) == 1 && pid == (int)g_pid)   // (a phoned taking over: the blocks so far)
        for (char *l = strchr(b, '\n'); l && g_cpn < CP_N; l = strchr(l, '\n')) {
            l++; unsigned long at; unsigned len; char tag[32];
            if (sscanf(l, "%lx %u %31s", &at, &len, tag) != 3 || at < CP_LO || at + len > CP_HI) continue;
            g_cp[g_cpn].at = at; g_cp[g_cpn].len = len; snprintf(g_cp[g_cpn].tag, sizeof g_cp[g_cpn].tag, "%s", tag); g_cpn++;
        }
    free(b); if (g_cpn) L("code space: %d blocks of this game kept", g_cpn); else cp_save();
    return 1;
}
static int cp_reach(uint64_t near, uint64_t a, uint32_t n) {
    if (!near) return 1;
    int64_t lo = (int64_t)a - (int64_t)near, hi = (int64_t)(a + n) - (int64_t)near;
    return lo > -0x7ff00000ll && lo < 0x7ff00000ll && hi > -0x7ff00000ll && hi < 0x7ff00000ll;
}
static int cp_alloc(const char *tag, uint32_t len, uint64_t near, uint64_t *out) {
    if (g_pid <= 0 || !g_cr3) return PH_CODE_NOGAME;
    if (!len || len > CP_HI - CP_LO || !tag[0] || strchr(tag, ' ') || strchr(tag, '\n')) return PH_CODE_BAD;
    if (!cp_session()) return PH_CODE_NOPOOL;
    for (int i = 0; i < g_cpn; i++) if (!strcmp(g_cp[i].tag, tag) && len <= g_cp[i].len) {
        if (!cp_reach(near, g_cp[i].at, len)) return PH_CODE_FAR;
        *out = g_cp[i].at; return PH_CODE_OK; }
    if (g_cpn >= CP_N) return PH_CODE_FULL;
    static uint8_t pool[CP_HI - CP_LO]; if (dr(CP_LO, pool, sizeof pool)) return PH_CODE_NOPOOL;   // (through the process: pages it in)
    for (uint64_t a = CP_LO; a + len <= CP_HI; a += 64) {   // the first free stretch: not ours, and 0 / CC (with 64 bytes after) in the game
        uint64_t e = a + len + 64 > CP_HI ? CP_HI : a + len + 64; int clean = 1;
        if (cp_used(a, a + len)) continue;
        for (uint64_t x = a; x < e && clean; x++) clean = pool[x - CP_LO] == 0 || pool[x - CP_LO] == 0xcc;
        if (!clean) continue;
        if (!cp_reach(near, a, len)) return PH_CODE_FAR;
        uint8_t ud[64]; for (int i = 0; i < 64; i += 2) ud[i] = 0x0f, ud[i + 1] = 0x0b;
        for (uint32_t o = 0; o < len; o += 64) if (prw(a + o, ud, len - o < 64 ? len - o : 64, 1)) return PH_CODE_NOPOOL;
        snprintf(g_cp[g_cpn].tag, sizeof g_cp[g_cpn].tag, "%s", tag); g_cp[g_cpn].at = a; g_cp[g_cpn].len = len; g_cpn++; cp_save();
        L("code space: %u bytes at %#lx for %s", len, (unsigned long)a, tag); *out = a; return PH_CODE_OK;
    }
    return PH_CODE_FULL;
}
// ---- data space for payloads (fbcode.h fb_data_alloc, PH_DATA): no fixed "free" area of the game's memory is proven
// unused, so the game gives us a block of its own heap: operator new (NEWF, load.asm's) called once per game process on
// a script thread through the always-on hook (NCREQ 4) and a thunk in our code space. Never freed (the game doesn't
// know it), it lasts the game's run; handed out by tag like code (16-aligned), in the same ledger ("D" / "d" lines).
static void dp_load(void) {
    if (g_dppid == g_pid) return;
    g_dppid = g_pid; g_dpn = 0; g_dpbase = 0;
    char *b = fb_slurp(CODEF, 16384, NULL); int pid = -1;
    if (b && sscanf(b, "pid %d", &pid) == 1 && pid == (int)g_pid)
        for (char *l = strchr(b, '\n'); l; l = strchr(l, '\n')) {
            l++; unsigned long at; unsigned len; char tag[32];
            if (sscanf(l, "D %lx %u", &at, &len) == 2 && len == DP_SIZE) g_dpbase = at;
            else if (g_dpn < CP_N && sscanf(l, "d %lx %u %31s", &at, &len, tag) == 3) { g_dp[g_dpn].at = at; g_dp[g_dpn].len = len; snprintf(g_dp[g_dpn].tag, sizeof g_dp[g_dpn].tag, "%s", tag); g_dpn++; }
        }
    free(b);
    for (int i = 0; i < g_dpn; i++) if (!g_dpbase || g_dp[i].at < g_dpbase || g_dp[i].at + g_dp[i].len > g_dpbase + DP_SIZE) { g_dpn = 0; break; }
}
static uint64_t dp_heap(void) {   // operator new(DP_SIZE) on a script thread: 0 = not now
    static const uint8_t th[] = {0x53, 0x48,0x8b,0x5f,0x08, 0x48,0x8b,0x07, 0x48,0x8b,0x38, 0xb8,0x00,0xb7,0x46,0x00, 0xff,0xd0, 0x48,0x89,0x03, 0x5b, 0xc3};
    // push rbx; mov rbx,[rdi+8] (NCRET); mov rax,[rdi]; mov rdi,[rax] (arg 0: the size); mov eax,NEWF; call rax; mov [rbx],rax; pop rbx; ret
    uint64_t at = 0, ret = 0; uint8_t cur[sizeof th];
    if (cp_alloc("fb.newthunk", sizeof th, 0, &at)) { L("data space: no code space for the thunk"); return 0; }
    if (dr(at, cur, sizeof cur)) return 0;
    if (memcmp(cur, th, sizeof th)) { if (cur[0] != 0x0f || cur[1] != 0x0b || prw(at, (void *)th, sizeof th, 1)) { L("data space: the thunk's block isn't ours"); return 0; } }
    uint32_t b0 = rdw(CTL + 0xe74), req = rdw(CTL + 0xe40); usleep(100000);
    if (rdw(CTL + 0xe74) == b0) { L("data space: the always-on hook isn't running (no native calls with the phone closed)"); return 0; }
    if (req != 0 && req != 3) { L("data space: a native call is running (%u): later", req); return 0; }
    uint32_t sid = rdw(CTL + 0xe68);
    if (w64(CTL + 0x650, DP_SIZE) || w32(CTL + 0xe44, 1) || w64(CTL + 0xe48, at) || w64(CTL + 0xe50, 0) || w32(CTL + 0xe68, 0) || w32(CTL + 0xe70, 0) || w32(CTL + 0xe40, 4)) return 0;
    for (int i = 0; i < 200 && rdw(CTL + 0xe40) != 3; i++) usleep(5000);
    int done = rdw(CTL + 0xe40) == 3; if (done) ret = rq(CTL + 0xe50);
    if (!done && rdw(CTL + 0xe40) == 4) w32(CTL + 0xe40, 0);   // (not taken in 1 s: withdrawn)
    w32(CTL + 0xe68, sid); if (done) w32(CTL + 0xe40, 0);
    L("data space: the game's heap gave %#lx (%u bytes)%s", (unsigned long)ret, DP_SIZE, done ? "" : ": no answer");
    return done ? ret : 0;
}
static int dp_alloc(const char *tag, uint32_t len, uint64_t *out) {
    if (FB_LEONIDA_PROFILE) return PH_CODE_NOPOOL;
    if (g_pid <= 0 || !g_cr3) return PH_CODE_NOGAME;
    if (!len || len > DP_SIZE || !tag[0] || strchr(tag, ' ') || strchr(tag, '\n')) return PH_CODE_BAD;
    if (!cp_session()) return PH_CODE_NOPOOL;
    dp_load();
    for (int i = 0; i < g_dpn; i++) if (!strcmp(g_dp[i].tag, tag) && len <= g_dp[i].len) { *out = g_dp[i].at; return PH_CODE_OK; }
    if (g_dpn >= CP_N) return PH_CODE_FULL;
    if (!g_dpbase && !(g_dpbase = dp_heap())) return PH_CODE_NOPOOL;
    uint64_t a = g_dpbase; for (int i = 0; i < g_dpn; i++) if (g_dp[i].at + g_dp[i].len > a) a = g_dp[i].at + g_dp[i].len;
    a = (a + 15) & ~15ull; if (a + len > g_dpbase + DP_SIZE) return PH_CODE_FULL;
    static uint8_t z[DP_SIZE]; if (dw(a, z, len)) return PH_CODE_NOPOOL;   // (zeroed: operator new's memory isn't)
    snprintf(g_dp[g_dpn].tag, sizeof g_dp[g_dpn].tag, "%s", tag); g_dp[g_dpn].at = a; g_dp[g_dpn].len = len; g_dpn++;
    cp_save(); L("data space: %u bytes at %#lx for %s", len, (unsigned long)a, tag); *out = a; return PH_CODE_OK;
}
// CODEW (fbcode.h fb_code_write): an app's bytes into its block, written by phoned - the only one that knows the game
// process of the moment (its page tables: g_cr3, found again for each game). Apps never write game code themselves.
static int cp_write(const char *tag, uint32_t off, const uint8_t *nw, const uint8_t *old, uint32_t n, uint64_t *blk) {
    if (g_pid <= 0 || !g_cr3) return PH_CODE_NOGAME;
    if (!n || n > PH_CODEW_MAX || !tag[0]) return PH_CODE_BAD;
    if (!cp_session()) return PH_CODE_NOPOOL;
    int b = -1; for (int i = 0; i < g_cpn; i++) if (!strcmp(g_cp[i].tag, tag)) b = i;
    if (b < 0 || off > g_cp[b].len || n > g_cp[b].len - off) return PH_CODE_NOBLOCK;
    uint64_t a = g_cp[b].at + off; uint32_t x0 = (uint32_t)(a - CP_LO); *blk = g_cp[b].at;
    static uint8_t cur[PH_CODEW_MAX];
    if (prw(a, cur, n, 0)) return PH_CODE_WRITE;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t c = cur[i], ud = (off + i) & 1 ? 0x0b : 0x0f;   // (blocks are 64-aligned: ud2 at even offsets)
        if (c == nw[i] || c == ud || (g_cpknown[x0 + i] && c == g_cpimg[x0 + i]) || (old && c == old[i])) continue;
        L("code space: %s +%#x (%u bytes): refused, byte %u is %02x (not filler, ours or the old one)", tag, off, n, i, c); return PH_CODE_BUSY;
    }
    if (!memcmp(cur, nw, n)) { memcpy(g_cpimg + x0, nw, n); memset(g_cpknown + x0, 1, n); return PH_CODE_OK; }   // (already there)
    if (prw(a, (void *)nw, n, 1) || prw(a, cur, n, 0) || memcmp(cur, nw, n)) { L("code space: %s +%#x (%u bytes): the write didn't take", tag, off, n); return PH_CODE_WRITE; }
    memcpy(g_cpimg + x0, nw, n); memset(g_cpknown + x0, 1, n);
    L("code space: wrote %u bytes at %#lx (%s +%#x)", n, (unsigned long)a, tag, off); return PH_CODE_OK;
}
// RODATAW (fbcode.h fb_rodata_write): a few bytes of the game's read-only data (a vtable entry, a table) changed for
// an app - by phoned, through its page tables of this game, so apps keep no page-table code. Only in the eboot's
// read-only data (01.002.001's program headers, +0x400000: .rodata 0x936c000..0xa2c8ec0, read-only after load
// 0xa2cc000..0xa7f0000), never code; compare and write; one owner per range (<PDIR>/rodata: a phoned taking over keeps
// it); writing the original back ends the patch.
#define RO1_LO 0x936c000ull
#define RO1_HI 0xa2c8ec0ull
#define RO2_LO 0xa2cc000ull
#define RO2_HI 0xa7f0000ull
#define ROF PDIR "/rodata"
#define RO_N 64
static struct { char tag[32]; uint64_t at; uint32_t n; uint8_t orig[PH_RODATA_MAX]; } g_ro[RO_N];
static int g_ron; static pid_t g_ropid = -1;
static void ro_save(void) {
    FILE *f = fopen(ROF ".new", "w"); if (!f) return;
    fprintf(f, "pid %d\n", (int)g_ropid);
    for (int i = 0; i < g_ron; i++) { fprintf(f, "%lx %u %s ", (unsigned long)g_ro[i].at, g_ro[i].n, g_ro[i].tag); for (uint32_t k = 0; k < g_ro[i].n; k++) fprintf(f, "%02x", g_ro[i].orig[k]); fputc('\n', f); }
    fclose(f); rename(ROF ".new", ROF);
}
static void ro_load(void) {
    if (g_ropid == g_pid) return;
    g_ropid = g_pid; g_ron = 0;
    char *b = fb_slurp(ROF, 32768, NULL); int pid = -1;
    if (b && sscanf(b, "pid %d", &pid) == 1 && pid == (int)g_pid)
        for (char *l = strchr(b, '\n'); l && g_ron < RO_N; l = strchr(l, '\n')) {
            l++; unsigned long at; unsigned n; char tag[32], hex[2 * PH_RODATA_MAX + 1];
            if (sscanf(l, "%lx %u %31s %128s", &at, &n, tag, hex) != 4 || !n || n > PH_RODATA_MAX || strlen(hex) != 2 * n) continue;
            g_ro[g_ron].at = at; g_ro[g_ron].n = n; snprintf(g_ro[g_ron].tag, sizeof g_ro[g_ron].tag, "%s", tag);
            for (unsigned k = 0; k < n; k++) { unsigned v; sscanf(hex + 2 * k, "%2x", &v); g_ro[g_ron].orig[k] = (uint8_t)v; }
            g_ron++;
        }
    free(b);
}
static int ro_write(const char *tag, uint64_t a, const uint8_t *nw, const uint8_t *old, uint32_t n) {
    if (g_pid <= 0 || !g_cr3) return PH_CODE_NOGAME;
    if (!n || n > PH_RODATA_MAX || !tag[0] || strchr(tag, ' ') || strchr(tag, '\n')) return PH_CODE_BAD;
    if (!((a >= RO1_LO && a + n <= RO1_HI) || (a >= RO2_LO && a + n <= RO2_HI))) return PH_CODE_RANGE;
    if (!cp_session()) return PH_CODE_NOPOOL;   // (the game's module isn't the known build: these ranges may not be either)
    ro_load();
    int mine = -1;
    for (int i = 0; i < g_ron; i++) if (a < g_ro[i].at + g_ro[i].n && g_ro[i].at < a + n) {
        if (strcmp(g_ro[i].tag, tag)) { L("rodata: %s at %#lx: refused, %s patched it", tag, (unsigned long)a, g_ro[i].tag); return PH_CODE_BUSY; }
        if (g_ro[i].at != a || g_ro[i].n != n) { L("rodata: %s at %#lx: refused, overlaps its own patch at %#lx", tag, (unsigned long)a, (unsigned long)g_ro[i].at); return PH_CODE_BAD; }
        mine = i;
    }
    uint8_t cur[PH_RODATA_MAX];
    if (prw(a, cur, n, 0)) return PH_CODE_WRITE;
    if (memcmp(cur, nw, n)) {
        if (memcmp(cur, old, n)) { L("rodata: %s at %#lx (%u bytes): refused, the bytes there aren't the old ones", tag, (unsigned long)a, n); return PH_CODE_BUSY; }
        if (prw(a, (void *)nw, n, 1) || prw(a, cur, n, 0) || memcmp(cur, nw, n)) { L("rodata: %s at %#lx (%u bytes): the write didn't take", tag, (unsigned long)a, n); return PH_CODE_WRITE; }
        L("rodata: %s wrote %u bytes at %#lx", tag, n, (unsigned long)a);
    }
    if (mine < 0 && memcmp(old, nw, n) && g_ron < RO_N) {   // a new patch: its original bytes (the old ones)
        snprintf(g_ro[g_ron].tag, sizeof g_ro[g_ron].tag, "%s", tag); g_ro[g_ron].at = a; g_ro[g_ron].n = n; memcpy(g_ro[g_ron].orig, old, n); g_ron++; ro_save();
    } else if (mine >= 0 && !memcmp(nw, g_ro[mine].orig, n)) {   // put back: the patch ends
        g_ro[mine] = g_ro[--g_ron]; ro_save(); L("rodata: %s at %#lx: back to the game's bytes", tag, (unsigned long)a);
    }
    return PH_CODE_OK;
}
static void cp_request(const struct ph_code *q, ssize_t qn, const struct sockaddr_in *to) {
    char tag[32]; memcpy(tag, q->tag, sizeof tag); tag[sizeof tag - 1] = 0;
    struct ph_codeack m; memset(&m, 0, sizeof m); uint64_t at = 0;
    if (q->h.type == PH_RODATAW) {
        const struct ph_rodataw *w = (const struct ph_rodataw *)q;
        m.status = qn < (ssize_t)sizeof *w ? PH_CODE_BAD : ro_write(tag, w->addr, w->data, w->old, w->n);
        at = qn < (ssize_t)sizeof *w ? 0 : w->addr; m.len = qn < (ssize_t)sizeof *w ? 0 : w->n;
        if (m.status && m.status != PH_CODE_BUSY) L("rodata: %s (%u bytes at %#lx): refused (%d)", tag, m.len, (unsigned long)at, m.status);
    } else if (q->h.type == PH_CODEW) {
        const struct ph_codew *w = (const struct ph_codew *)q; int o = w->flags & PH_CODEW_OLD;
        uint32_t n = w->n; size_t need = offsetof(struct ph_codew, data) + (size_t)n * (o ? 2 : 1);
        m.status = qn < (ssize_t)offsetof(struct ph_codew, data) || n > (o ? PH_CODEW_MAX / 2 : PH_CODEW_MAX) || (size_t)qn < need ? PH_CODE_BAD
                 : cp_write(tag, w->off, w->data, o ? w->data + n : NULL, n, &at);
        m.len = n; if (m.status && m.status != PH_CODE_BUSY) L("code space: write to %s (%u bytes): refused (%d)", tag, n, m.status);
    } else {
        m.status = q->h.type == PH_DATA ? dp_alloc(tag, q->len, &at) : cp_alloc(tag, q->len, q->near, &at); m.len = q->len;
        if (m.status) L("%s space: %s (%u bytes): refused (%d)", q->h.type == PH_DATA ? "data" : "code", tag, q->len, m.status);
    }
    m.addr = at; m.game = g_pid > 0 ? g_pid : 0;
    m.h.type = PH_CODEACK; m.h.ver = PH_VER; m.h.len = sizeof m; m.h.token = q->h.token; memcpy(m.h.slug, q->h.slug, sizeof m.h.slug); memcpy(m.tag, tag, sizeof tag);
    sendto(g_sock, &m, sizeof m, 0, (const struct sockaddr *)to, sizeof *to);
}
static void net_poll(double t) {
    union { struct ph_hdr h; struct ph_reg r; struct ph_scr s; struct ph_pic p; struct ph_int i; struct ph_text x; struct ph_code c; struct ph_codew w; struct ph_rodataw ro; uint8_t b[sizeof(struct ph_pic) + 64]; } m;
    struct sockaddr_in from; socklen_t fl;
    for (int guard = 0; guard < 64; guard++) {
        fl = sizeof from; ssize_t n = recvfrom(g_sock, &m, sizeof m, MSG_DONTWAIT, (struct sockaddr *)&from, &fl);
        if (n < (ssize_t)sizeof(struct ph_hdr) || m.h.ver != PH_VER) return;
        m.h.slug[sizeof m.h.slug - 1] = 0;
        if (m.h.type == PH_CODE || m.h.type == PH_DATA || m.h.type == PH_CODEW || m.h.type == PH_RODATAW) { if (n >= (ssize_t)sizeof(struct ph_code) || m.h.type == PH_CODEW || m.h.type == PH_RODATAW) cp_request(&m.c, n, &from); continue; }   // (any payload: no registration)
        struct app *a = app_find(m.h.slug);
        if (m.h.type == PH_REG && n >= (ssize_t)PH_REG_V3) {
            if (a && a->token == m.h.token) { a->heard = t; a->addr = from; reply(a, &from, PH_ACK, a->slug, a->token); continue; }
            struct app *stg = a ? &g_stage[a - A] : NULL; int k = a ? (int)(a - A) : 0;
            if (stg && stg->used && stg->token == m.h.token) { stg->heard = t; stg->addr = from; reply(stg, &from, PH_ACK, stg->slug, stg->token); continue; }
            if (a && !a->ready) { app_drop(k, "re-registered"); a = stg = NULL; }   // (not shown yet: nothing to keep)
            if (stg) stage_free(stg);
            else { k = ids_slot(m.h.slug, m.r.glyph < NGLYPHS ? m.r.glyph : 0); if (k < 0) { k = 0; while (k < PH_MAXAPPS && A[k].used) k++; } }
            if ((!stg && k == PH_MAXAPPS) || !m.r.screen_size || m.r.screen_size > 512 * 1024 || m.r.nev > PH_MAXEV || m.r.glyph >= NGLYPHS) { L("app %s refused", m.h.slug); continue; }
            a = stg ? stg : &A[k]; memset(a, 0, sizeof *a);
            if (stg) L("app %s registers again: shown as it was until its new screen is in", m.h.slug);
            a->used = 1; if (!stg) g_appsdirty = 1; strncpy(a->slug, m.h.slug, sizeof a->slug - 1); memcpy(a->name, m.r.name, sizeof a->name); a->name[sizeof a->name - 1] = 0;
            a->token = m.h.token; a->addr = from; a->heard = t; a->glyph = m.r.glyph; a->nev = m.r.nev; a->card = m.r.card; a->card_art = m.r.card_art <= NGLYPHS ? m.r.card_art : 0; a->build = m.r.build;
            // The older Digamma icon flag occupied the later tagged bit.
            a->tagged = n >= (ssize_t)offsetof(struct ph_reg, version) && (m.r.flags & PH_REG_TAGGED);
            memcpy(a->ev, m.r.ev, sizeof m.r.ev);
            if (n >= (ssize_t)sizeof(struct ph_reg)) { memcpy(a->version, m.r.version, sizeof a->version); a->version[sizeof a->version - 1] = 0; }
            if (n >= (ssize_t)offsetof(struct ph_reg, version) && m.r.nev == PH_MAXEV && m.r.nev_ext <= PH_MAXEV_ALL - PH_MAXEV) {   // events 32..
                memcpy(a->ev + PH_MAXEV, m.r.ev_ext, m.r.nev_ext * 4); a->nev = PH_MAXEV + m.r.nev_ext; }
            a->id = 0x1000 + (uint32_t)a->glyph * 0x40 + (uint32_t)k;   // the framework tile shows glyph (id - 0x1000) / 0x40
            ids_note(a->slug, a->id);
            a->npages = m.r.npages >= 1 && m.r.npages <= PH_MAXPAGES ? m.r.npages : 1; a->single = m.r.flags & PH_REG_SINGLE; a->tabs = a->single ? m.r.tabs : m.r.tabs <= a->npages ? m.r.tabs : 0; { uint32_t o = 0;
                for (int i = 0; i < a->npages; i++) { a->poff[i] = o; a->psz[i] = a->npages == 1 ? m.r.screen_size : m.r.page_size[i]; o += a->psz[i]; }
                if (o != m.r.screen_size) { L("app %s refused (page sizes)", m.h.slug); memset(a, 0, sizeof *a); continue; } }
            a->ssize = m.r.screen_size; a->screen = malloc(a->ssize); a->got = calloc((a->ssize + PH_CHUNK - 1) / PH_CHUNK, 1);
            if (!a->screen || !a->got) { if (stg) stage_free(stg); else app_drop(k, "out of memory"); continue; }
            for (int i = 0; i < m.r.npics && i < PH_MAXPICS; i++) {
                struct pic *p = &a->pic[a->npics];
                if (!m.r.pic_size[i] || m.r.pic_size[i] > PH_PICMAX) { L("app %s: picture %d refused (size %u)", a->slug, i, m.r.pic_size[i]); break; }   // (the ones after it too: their indexes)
                p->key = m.r.pic_key[i]; p->size = m.r.pic_size[i]; p->w = m.r.pic_w[i]; p->h = m.r.pic_h[i]; p->fmt = m.r.pic_fmt[i];
                p->data = malloc(p->size); p->got = calloc((p->size + PH_CHUNK - 1) / PH_CHUNK, 1);
                if (!p->data || !p->got) { free(p->data); free(p->got); memset(p, 0, sizeof *p); break; }
                a->npics++;
            }
            if ((m.r.flags & PH_REG_LIVE_PAGE) && a->single && m.r.live_page < PH_VPAGES && a->npics &&
                a->pic[0].w == 256 && a->pic[0].h == 256 && a->pic[0].fmt == 0x62 &&
                a->pic[0].size == 65536 && !pic_shared(a->pic[0].key)) {
                a->live_picture = 1;
                a->live_page = m.r.live_page;
            } else if (a->npics == m.r.npics && (a->legacy_video = legacy_video_kind(&m.r, (size_t)n))) {
                a->legacy_flags = m.r.flags;
                a->live_picture = 1;
                a->live_page = 1;
                L("app %s: legacy %s enabled (%u-byte registration)", a->slug,
                  a->legacy_video == FB_LEGACY_DIGAMMA ? "video and controller" : "video", (unsigned)n);
            }
            L("app %s (%s) registered: id %x, glyph %u, %u events, screen %u bytes, %d pictures", a->slug, a->name, a->id, a->glyph, a->nev, a->ssize, a->npics);
            reply(a, &from, PH_ACK, a->slug, a->token); continue;
        }
        if (a && a->token != m.h.token && g_stage[a - A].used && g_stage[a - A].token == m.h.token) {   // the staged registration's messages
            int k = (int)(a - A); struct app *s = &g_stage[k]; s->heard = t; s->addr = from;
            switch (m.h.type) {
            case PH_SCR:
                if (m.s.off % PH_CHUNK == 0 && m.s.n <= PH_CHUNK && m.s.off + m.s.n <= s->ssize && n >= (ssize_t)(offsetof(struct ph_scr, data) + m.s.n)) {
                    memcpy(s->screen + m.s.off, m.s.data, m.s.n);
                    if (!s->got[m.s.off / PH_CHUNK]) { s->got[m.s.off / PH_CHUNK] = 1; s->sgot += m.s.n; }
                    if (s->sgot == s->ssize) { s->ready = 1; L("app %s ready (screen complete)", s->slug); stage_swap(k); } }
                break;
            case PH_INT: if (m.i.i == PH_I_CARD_HOTKEY) s->card_hotkey = m.i.v != 0; else if (m.i.i == PH_I_CARD_SHOW) s->card_off = !m.i.v; else if (m.i.i < PH_INTS) s->iv[m.i.i] = m.i.v; break;
            case PH_TEXT: if (m.x.i < PH_TEXTS) { m.x.s[PH_TEXTLEN - 1] = 0; memcpy(s->tv[m.x.i], m.x.s, PH_TEXTLEN); } break;
            case PH_PIC: pic_chunk(s, &m.p, n); break;
            case PH_PING: reply(s, &from, PH_ACK, s->slug, s->token); break;
            case PH_BYE: stage_free(s); break;
            }
            continue;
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
                        g_was[0] = 0; int pg = g_vpage; set_active((int)(a - A)); g_vpage = pg; vpage_force(); L("app %s: back, still on screen (page %d)", a->slug, pg);
                        if (g_wasto) { g_wasto = 0; g_inapp = 1; g_focus = 1; set_int(3, 1); screen_switch((int)(a - A)); } } }
            }
            break;
        case PH_INT: if (m.i.i == PH_I_CARD_HOTKEY) { if (a->card_hotkey != (m.i.v != 0)) L("app %s: Triangle %s", a->slug, m.i.v ? "opens it" : "off");   // (resent with every registration)
                                             a->card_hotkey = m.i.v != 0; card_update(); }
            else if (m.i.i == PH_I_CARD_SHOW) { if (a->card_off != !m.i.v) L("app %s: card %s", a->slug, m.i.v ? "shown" : "hidden");
                                             a->card_off = !m.i.v; card_update(); }
            else if (m.i.i == PH_I_PAGE) {   // phone_page(): only the app on screen moves its own pages
                if (g_active == (int)(a - A) && a->single && g_inapp && m.i.v >= 0 && m.i.v < PH_VPAGES) vpage_set(m.i.v, "app"); }
            else if (m.i.i < PH_INTS) { a->iv[m.i.i] = m.i.v; if (g_active == (int)(a - A) && !(a->single && ISLOT(m.i.i) == 9)) set_int(ISLOT(m.i.i), m.i.v); if (g_card == (int)(a - A)) card_update(); } break;
        case PH_TEXT: if (m.x.i < PH_TEXTS) { m.x.s[PH_TEXTLEN - 1] = 0; memcpy(a->tv[m.x.i], m.x.s, PH_TEXTLEN); if (g_active == (int)(a - A)) set_text(TSLOT(m.x.i), m.x.s);
                if (g_card == (int)(a - A)) card_update(); } break;
        case PH_PIC: pic_chunk(a, &m.p, n); break;
        case PH_PING: reply(a, &from, PH_ACK, a->slug, a->token); break;
        case PH_BYE: if (g_stage[a - A].used) { L("app %s: its old run stopped (the new one is coming in)", a->slug); break; }   // (shown until the new one replaces it)
            app_drop((int)(a - A), "stopped"); break;
        }
    }
}
static void apps_timeout(double t) {
    for (int k = 0; k < PH_MAXAPPS; k++) {
        if (g_stage[k].used && t - g_stage[k].heard > PH_TIMEOUT) { L("app %s: its new registration went quiet", g_stage[k].slug); stage_free(&g_stage[k]); }
        if (A[k].used && !g_stage[k].used && t - A[k].heard > PH_TIMEOUT) app_drop(k, "no heartbeat"); }   // (the old run of an app registering again: kept until the new one is in)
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
#include "foreground_pad.h"
static uint32_t g_lastgrid;   // the grid icon focused when the app was opened (a bounce re-posts it)
static double ms(void) { double t = phone_now(); return (t - (long)t) * 1000; }   // log: the millisecond   // g_onpage: page n >= 1 on screen
static void vpage_reset(void);
static int g_gridseen;   // a home grid focus came since this phoned started: g_active says what's on screen
static void grid_focus(const uint32_t e4[4]) {   // home grid focus: one of ours? (the page goes back to 0 after each load)
    g_gridseen = 1;
    if (!g_alt) { g_alt = 1; L("launcher in: the page slot takes its table entry"); page_arm(-1, 0); }
    g_page = 0; g_inapp = 0; g_onpage = 0; g_lastgrid = e4[2];
    int k = -1; for (int i = 0; i < PH_MAXAPPS; i++) if (A[i].used && A[i].ready && A[i].id == e4[2]) k = i;
    if (e4[2] == CARD_FOCUS_HASH) L("card focused");
    int gone = k < 0 && e4[2] >= 0x1000 && e4[2] < 0x1000 + NGLYPHS * 0x40u;   // one of our ids with no app: a tile the open
    if (gone) L("grid focus %08x: a removed app's tile (the open home screen keeps it until the phone opens again)", e4[2]);   // list still shows
    if (k >= 0) g_focus = 1;            // a custom app: Cross opens it
    else if (gone) { g_focus = 0; screen_switch(-1); }   // (not the card app's screen: Cross on it opened FruityFish)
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
    set_int(8, n); set_int(10, n); g_ftime = phone_now() + FDELAY; g_fphase = 0;
    if (n != g_vpage) { g_vpage = n; L("page %d of %s (%s)", n, A[g_active].slug, why); send_event(&A[g_active], PH_EV_PAGE + n); }
}
// (written again even when our copy says 0: the field is the game's PhoneNav header value, which the game's own apps
// change behind us - Hello World opened with its pages hidden, the shared header and credits shown)
// The focus page (int 9, ui.FPAGE): written FDELAY after the page value, once the page is visible: a page's setFocus
// (ui.focus_on_enter) bound to the page value itself ran before its page was shown and took nothing (the tab bar did)
static void vpage_force(void) { g_iset[8] = g_iset[10] = 0; set_int(8, g_vpage); set_int(10, g_vpage); g_ftime = phone_now() + FDELAY; g_fphase = 0; }
#define FPAGE_NONE 127   // (ui.focus_on_enter: every setFocus's index past its children)
// phoned/nc: the always-on hook's state for apps and tests, every 5 s while it is on: "<calls/s> <done> <who> <via>
// <8 script ids seen>" (CTL NCBEAT, NCDONE, NCWHO, NCVIA, NCSEEN). Logged when it first moves.
static void nc_tick(double t) {
    static double tl; static uint32_t lb; static int said;
    if (!g_nt || !(g_hmask >> H_PP & 1) || t - tl < 5) return;
    uint32_t v[12]; if (dr(CTL + 0xe74, v, 4) || dr(CTL + 0xe6c, v + 1, 8) || dr(CTL + 0xed8, v + 3, 4) || dr(CTL + 0xe78, v + 4, 32)) return;
    double rate = tl > 0 ? (double)(uint32_t)(v[0] - lb) / (t - tl) : 0; tl = t; lb = v[0];
    if (rate > 0 && !said++) L("always-on hook live: %.0f calls/s", rate);
    char b[200]; int n = snprintf(b, sizeof b, "%.0f %u %u %u %u %u %u %u %u %u %u %u\n", rate, v[3], v[1], v[2], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11]);
    fb_put(PDIR "/nc", b, (size_t)n);
}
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
    for (int n = 0; n < (g_active >= 0 && A[g_active].single ? NVPAGES : NPAGES); n++) if (g_active >= 0 && (e4[1] == PAGE_HASH[n] || e4[2] == PAGE_HASH[n] || e4[3] == PAGE_HASH[n])) {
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
static struct launch { char slug[24]; int tries, stopped, want, parked, upd, oldctl; double last, wantt, updt; pid_t game; long long cm, cs; int cres; char was[65], now[65]; } g_ln[32];   // upd: payload_update's state; cm/cs/cres: the app.elf last checked (mtime, size) and the answer   // parked: a boot payload waiting for the game to close   // want: switched on (<dir>/start)
static struct launch *launch_get(const char *slug) {
    for (int i = 0; i < 32; i++) if (g_ln[i].slug[0] && !strncmp(g_ln[i].slug, slug, 24)) return &g_ln[i];
    for (int i = 0; i < 32; i++) if (!g_ln[i].slug[0]) { strncpy(g_ln[i].slug, slug, 23); return &g_ln[i]; }
    return NULL;
}
#define APP_FB "fruitbasket"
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
// the whole console down. So after GUARD_AFTER crashed sessions in a row (a game dump appeared for a game we hooked, with
// no clean session between), phoned hooks nothing and starts no game payloads until the console reboots. A session that
// ends without a dump resets the count. GUARD holds "<boot time> <crashes in a row>" (phoned is re-sent often);
// <PDIR>/unguard or a reboot clears it.
// The dump is DUMPS/PPSA38500_<epoch>, made when the game crashes (it lives ~5 s more) and deleted by Crash Report
// ~3 s after it's gone: it is polled every 2 s while the hooked game runs, and for 10 s after.
#define DUMPS "/user/devlog/system/sce_coredumps.0"
#define GUARD PDIR "/crashed"
#define GUARD_AFTER 2
static int g_guard, g_crashes; static time_t g_twfrom, g_twatch;   // the session's start; dumps since g_twfrom are looked for until g_twatch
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
static void guard_save(void) {
    if (!g_crashes) { unlink(GUARD); return; }
    char b[48]; int n = snprintf(b, sizeof b, "%ld %d\n", fb_boot_time(), g_crashes); fb_put(GUARD, b, (size_t)n);
}
static void guard_load(void) {   // (an older phoned's file: "<boot time>" alone, written on its first crash: one crash)
    char *b = fb_slurp(GUARD, 48, NULL); long was = 0; int c = 0; if (b) { char *e = NULL; was = strtol(b, &e, 10); c = e && *e == ' ' ? atoi(e + 1) : 1; } free(b);
    if (!was || labs(was - fb_boot_time()) >= 30) { unlink(GUARD); return; }
    g_crashes = c;
    if (c >= GUARD_AFTER) { g_guard = 1; L("crash guard: on (%d game crashes in a row this boot): reboot to hook the game again", c); }
    else L("crash guard: %d game crash(es) in a row this boot (on at %d)", c, GUARD_AFTER);
}
static void guard_check(void) {
    if (g_guard || !g_twatch) return;
    char name[256];
    if (dump_since(g_twfrom - 2, name, sizeof name)) {
        g_twatch = 0; g_crashes++; guard_save();
        if (g_crashes >= GUARD_AFTER) { g_guard = 1; L("crash guard: the game crashed again (dump %s, %d in a row): no hooks or game payloads until the console reboots", name, g_crashes); }
        else L("crash guard: the game crashed (dump %s, %d in a row): the next game is still hooked; on at %d", name, g_crashes, GUARD_AFTER);
    } else if (time(NULL) > g_twatch) { g_twatch = 0; if (g_crashes) { g_crashes = 0; guard_save(); L("crash guard: a clean session: the crash count is reset"); } }
}
static void guard_tick(double t) {
    static double tl; if (t - tl < 2) return; tl = t;
    if (phone_trigger("unguard")) { g_guard = 0; g_crashes = 0; g_twatch = 0; unlink(GUARD); L("crash guard: lifted (unguard)"); }
    guard_check();
}

// A payload (app.json "kind": "payload", e.g. a radio or MVFG): it never registers with us, so it is not retried, and
// it is not sent while its "running" checks (repo Running:, fbutil.h fb_running) find it already running.
// app.json "start": "boot" - once a console boot, and only while the game isn't running (MVFG: its launcher must be
// resident before the game starts); "game" - once for each game session (a radio that attaches to one game process;
// it keeps a single instance itself); else once a boot, whenever. <dir>/booted holds the boot time it was started in
// (phoned itself is re-sent often).
// An update: a payload's app.elf changed while its old copy runs (a store install, a copy over FTP). The old copy is
// replaced once the game isn't running (the user gets a PS5 notice to close it), or at once with "update": "live" (a
// payload that's fine being swapped mid-game: per "stop" if it has one, else the new build retires the old one itself):
// app.json "update": "takeover" - the new build is just sent (it retires the old
// one itself: ps5-mvfg's launcher, whose armed launch injector must not be killed); else "stop": "kill" ends it by its
// running name, "clean" asks it through <dir>/stop; once it's gone the new one is sent ("game": with the next game).
// No "stop" or "update": it can't be replaced, it starts after a restart. <dir>/started (fbutil.h fb_started_put) holds
// the file last sent; with none (an older phoned, or sent by hand), an app.elf newer than <dir>/booted counts as changed.
struct notify_req { char pad[45]; char message[3075]; };   // (the payload SDK's hello_world sample's layout)
int sceKernelSendNotificationRequest(int, struct notify_req *, size_t, int);
static void notify(const char *msg) { struct notify_req r; memset(&r, 0, sizeof r); snprintf(r.message, sizeof r.message, "%s", msg); sceKernelSendNotificationRequest(0, &r, sizeof r, 0); L("notified: %s", msg); }
#define UPD_WAIT 20.0   // seconds for the old copy to end
enum { UPD_NONE, UPD_ENDING, UPD_GAME, UPD_STUCK, UPD_NEVER };
static int file_sha(const char *path, char h[65]) {
    FILE *f = fopen(path, "rb"); if (!f) return -1;
    struct sha256 s; sha256_init(&s); static unsigned char b[1 << 16]; size_t n;
    while ((n = fread(b, 1, sizeof b, f)) > 0) sha256_update(&s, b, n);
    fclose(f); sha256_hex(&s, h); return 0;
}
static void payload_started(const char *slug, const char *elf) {   // after a send: its <dir>/started
    char d[160], h[65] = ""; snprintf(d, sizeof d, FB_APPS "/%s", slug); file_sha(elf, h); fb_started_put(d, elf, h);
}
static int payload_changed(const char *slug, const char *elf, struct launch *l) {   // 1: app.elf isn't the file last sent (l->was, l->now: their shas)
    struct stat st; char p[256]; if (stat(elf, &st)) return 0;
    if (st.st_mtime == l->cm && st.st_size == l->cs) return l->cres;   // (checked before: not hashed again)
    l->cm = st.st_mtime; l->cs = st.st_size; l->cres = 0;
    snprintf(p, sizeof p, FB_APPS "/%s/started", slug); char *b = fb_slurp(p, 160, NULL);
    if (b) {
        long long m = 0, z = 0; char was[65] = ""; sscanf(b, "%lld %lld %64s", &m, &z, was); free(b);
        if (m == st.st_mtime && z == st.st_size) return 0;
        if (file_sha(elf, l->now)) return 0;
        if (!strcmp(was, l->now)) { payload_started(slug, elf); return 0; }   // (touched, not changed)
        snprintf(l->was, sizeof l->was, "%s", was);
    } else {
        struct stat bs; snprintf(p, sizeof p, FB_APPS "/%s/booted", slug);
        if (stat(p, &bs) || st.st_mtime <= bs.st_mtime + 2) return 0;
        snprintf(l->was, sizeof l->was, "?"); file_sha(elf, l->now);
    }
    return l->cres = 1;
}
// 1: handled (the caller sends nothing now); 0: carry on as usual
static int payload_update(const char *slug, const char *name, const char *elf, const char *start, const char *stop, const char *upd, const char *run, int busy, struct launch *l) {
    char p[256];
    if (l->upd == UPD_ENDING) {
        if (busy) {
            if (phone_now() - l->updt < UPD_WAIT) return 1;
            L("payload %s: the old copy didn't end in %.0f s: the new build starts after a restart", slug, UPD_WAIT); l->upd = UPD_STUCK; return 1;
        }
        snprintf(p, sizeof p, FB_APPS "/%s/stop", slug); unlink(p);
        l->upd = UPD_NONE;
        l->cm = 0;   // (app.elf is checked again: payload_once's send records it as started)
        if (!strcmp(start, "game")) { L("payload %s: the old copy ended: the new build starts %s", slug, g_pid > 0 ? "now" : "with the next game"); l->game = 0; return 1; }
        int r = elf_send(elf); L("payload %s: %s (sha %.8s -> %.8s)", slug, r ? "update: launch failed" : "updated, restarted", l->was, l->now);
        if (!r) { payload_started(slug, elf); char t[32]; int n = snprintf(t, sizeof t, "%ld\n", fb_boot_time()); snprintf(p, sizeof p, FB_APPS "/%s/booted", slug); fb_put(p, t, (size_t)n); }
        l->tries = 1; l->cm = 0; return 1;
    }
    if (!busy || l->upd == UPD_STUCK || l->upd == UPD_NEVER || !payload_changed(slug, elf, l)) return 0;
    int live = !strcmp(upd, "live"), kill_ = !strcmp(stop, "kill"), clean = !strcmp(stop, "clean"), take = !strcmp(upd, "takeover") || (live && !kill_ && !clean);
    char msg[128];
    if (!take && !kill_ && !clean) {
        L("payload %s: a new build is installed (sha %.8s -> %.8s); it can't be stopped (no \"stop\" in app.json): it starts the next time it's sent", slug, l->was, l->now); l->upd = UPD_NEVER; return 0;   // (no notice: nothing the player can do)
    }
    if (g_pid > 0 && !live) {
        if (l->upd != UPD_GAME) {
            L("payload %s: a new build is installed (sha %.8s -> %.8s): it replaces the running one once the game closes", slug, l->was, l->now);
            snprintf(msg, sizeof msg, "%s updated: close the game to finish the update", name); notify(msg);
        }
        l->upd = UPD_GAME; return 0;
    }
    if (take) {
        int r = elf_send(elf); L("payload %s: %s (sha %.8s -> %.8s): the new build takes over from the old one", slug, r ? "update: launch failed" : "updated", l->was, l->now);
        if (!r) { payload_started(slug, elf); char t[32]; int n = snprintf(t, sizeof t, "%ld\n", fb_boot_time()); snprintf(p, sizeof p, FB_APPS "/%s/booted", slug); fb_put(p, t, (size_t)n); }
        l->upd = r ? UPD_STUCK : UPD_NONE; l->tries = 1; l->cm = 0; return 1;
    }
    if (kill_) { int n = fb_kill(run); L("payload %s: a new build is installed (sha %.8s -> %.8s): ended the old copy (%d process%s)", slug, l->was, l->now, n, n == 1 ? "" : "es"); }
    else { snprintf(p, sizeof p, FB_APPS "/%s/stop", slug); FILE *f = fopen(p, "w"); if (f) fclose(f); L("payload %s: a new build is installed (sha %.8s -> %.8s): asked the old copy to stop", slug, l->was, l->now); }
    l->upd = UPD_ENDING; l->updt = phone_now(); return 1;
}
static int payload_once(const char *slug, const char *elf, struct launch *l) {
    char p[256], kind[16] = "", start[8] = "", run[256] = "", stop[8] = "", upd[12] = "", name[48] = ""; snprintf(p, sizeof p, FB_APPS "/%s/app.json", slug);
    char *j = fb_slurp(p, 8192, NULL); fb_json_str(j, "kind", kind, sizeof kind); fb_json_str(j, "start", start, sizeof start); fb_json_str(j, "name", name, sizeof name);
    if (!name[0]) snprintf(name, sizeof name, "%s", slug);
    fb_json_str(j, "running", run, sizeof run); fb_json_str(j, "stop", stop, sizeof stop); fb_json_str(j, "update", upd, sizeof upd); free(j);
    if (strcmp(kind, "payload")) return 0;
    // (switched on while the copy switched off still exits: its check still finds it - tried again for 20 s)
    int busy = fb_running(run), wait = busy && l->want && phone_now() - l->wantt < 20;
    if (!wait && payload_update(slug, name, elf, start, stop, upd, run, busy, l)) return 1;
    if (!strcmp(start, "game")) {
        if (g_pid <= 0 || l->game == g_pid || g_guard || wait) return 1;
        l->game = g_pid; l->want = 0;
        if (busy) { L("payload %s: already running (%s): not sent again", slug, run); return 1; }
        int r = elf_send(elf); L("payload %s: %s for game %d", slug, r ? "launch failed" : "started", (int)g_pid); if (!r) { payload_started(slug, elf); l->cm = 0; } return 1;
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
    if (!r) { char t[32]; int n = snprintf(t, sizeof t, "%ld\n", now); fb_put(p, t, (size_t)n); payload_started(slug, elf); }
    return 1;
}
// FruityMusic's radio and PedSwitcher write phoned's native-call block themselves. Before these versions they wrote it
// at its old fixed place (0xE7C2000), which is the game's own table (issue #8): an older one isn't started, and a copy
// still running is asked to end (the radio payload through its stop file, the app through its owner token, client.c).
// Their newer builds find the block through phoned/ctl (fbutil.h fb_ctl).
static const struct { const char *slug, *min, *name; } CTL_MIN[] = {
    {"fruityfish_radio", "0.2.3", "FruityMusic"}, {"pedswap", "0.1.2", "PedSwitcher"} };
static int ctl_too_old(const char *slug, struct launch *l) {   // 1: not started (and retired if it runs)
    const char *min = NULL, *name = NULL;
    for (size_t i = 0; i < sizeof CTL_MIN / sizeof CTL_MIN[0]; i++) if (!strcmp(slug, CTL_MIN[i].slug)) { min = CTL_MIN[i].min; name = CTL_MIN[i].name; }
    if (!min) return 0;
    char p[256], ver[24] = "", run[256] = ""; snprintf(p, sizeof p, FB_APPS "/%s/app.json", slug);
    char *j = fb_slurp(p, 8192, NULL); fb_json_str(j, "version", ver, sizeof ver); fb_json_str(j, "running", run, sizeof run); free(j);
    if (ver[0] && fb_vercmp(ver, min) >= 0) {
        if (l->oldctl == 2) { snprintf(p, sizeof p, FB_APPS "/%s/stop", slug); unlink(p); }   // (our stop file: not for the new build)
        l->oldctl = 0; return 0;
    }
    if (!l->oldctl) {
        L("app %s %s: writes the native-call block at its old place (the game's own memory): not started until it's %s or newer", slug, ver[0] ? ver : "?", min);
        char msg[128]; snprintf(msg, sizeof msg, "%s needs an update for this FruitBasket: update it in FruitBasket's Installed", name); notify(msg);
        l->oldctl = 1;
    }
    if (run[0]) {   // a payload: its "stop": "clean" file while it still runs
        snprintf(p, sizeof p, FB_APPS "/%s/stop", slug);
        if (fb_running(run)) { struct stat st; if (stat(p, &st)) { FILE *f = fopen(p, "w"); if (f) fclose(f); L("app %s: asked the running old copy to stop", slug); } l->oldctl = 2; }
        else if (l->oldctl == 2) { unlink(p); l->oldctl = 1; }
    } else if (app_find(slug)) {   // an app: a new owner token ends the running copy (client.c checks it every second)
        snprintf(p, sizeof p, FB_APPS "/%s/owner", slug); fb_put(p, "ctl-too-old", 11);
    }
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
        if (ctl_too_old(e->d_name, l)) continue;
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
// an install, at once when it has this one's springboards (it updates the hooks' code while the game runs and reads
// phoned/seen for the screens the game showed), else once the game isn't running. One that
// doesn't take over in 10 s is marked bad (phoned/bad) and not tried again.
#ifndef PHONED_VERSION
#define PHONED_VERSION FB_VERSION
#endif
#define HOSTPKG FB_APPS "/phoned"
static long g_tinst;   // the installed phoned package's build stamp (host_newer)
__attribute__((used)) static const char fb_spring[] = "FBSPRING:" SB_ID;   // (in the ELF: a phoned with these springboards takes over mid-game)
static int g_insthot;  // the installed phoned has them
static int host_newer(char ver[24], char restart[16]) {   // the installed phoned package: newer than this one, not bad
    if (FB_LEONIDA_PROFILE) return 0;   // an automatic switch to the standard host can bring back the conflict
    char *j = fb_slurp(HOSTPKG "/app.json", 8192, NULL); ver[0] = 0; fb_json_str(j, "version", ver, 24);
    if (restart) { restart[0] = 0; fb_json_str(j, "restart", restart, 16); } free(j);
    struct stat st; int c = ver[0] ? fb_vercmp(ver, PHONED_VERSION) : -1;
    if (c < 0 || stat(HOSTPKG "/app.elf", &st)) return 0;
    static time_t seen; static long t; if (st.st_mtime != seen) {   // (read again only when it changes)
        size_t n = 0; char *e = fb_slurp(HOSTPKG "/app.elf", 64 << 20, &n); t = fb_stamp_time(e, n, "PHSTAMP:");
        g_insthot = 0; for (size_t i = 0; e && !g_insthot && i + sizeof fb_spring - 1 <= n; i++) g_insthot = !memcmp(e + i, fb_spring, sizeof fb_spring - 1); free(e); seen = st.st_mtime; }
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
    if (g_hostwait || g_legacy) fprintf(f, "phoned\n");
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
// loop profile (DEV): the slowest pass of each section over 10 s, logged when a section took over 30 ms
static double g_pt, g_pmax[11];
#define PROF_BEGIN() (g_pt = phone_now())
#define PROF(i) do { double _n = phone_now(); if (_n - g_pt > g_pmax[i]) g_pmax[i] = _n - g_pt; g_pt = _n; } while (0)
static void prof_report(double t) {
    static double tl; static unsigned passes; passes++;
    if (t - tl < 10) return;
    double m = 0; for (int i = 0; i < 11; i++) if (g_pmax[i] > m) m = g_pmax[i];
    if (m > 0.03) L("loop: %u passes/10 s, slowest ms: net %.0f host %.0f gta %.0f guard %.0f wk %.0f model %.0f grid %.0f pics %.0f files %.0f focus %.0f values %.0f",
        passes, g_pmax[0]*1e3, g_pmax[1]*1e3, g_pmax[2]*1e3, g_pmax[3]*1e3, g_pmax[4]*1e3, g_pmax[5]*1e3, g_pmax[6]*1e3, g_pmax[7]*1e3, g_pmax[8]*1e3, g_pmax[9]*1e3, g_pmax[10]*1e3);
    else L("loop: %u passes/10 s", passes);
    memset(g_pmax, 0, sizeof g_pmax); passes = 0; tl = t;
}
static void host_tick(double t) {   // every 5 s: a newer phoned installed? hand over now, or once the game closes
    static double tl; if (t - tl < 5) return; tl = t;
    char ver[24], restart[16]; int newer = host_newer(ver, restart);
    if (newer && g_pid > 0 && g_insthot && !g_legacy && strcmp(restart, "required")) { handoff("installed, while the game runs"); return; }
    if (newer && g_pid > 0 && !g_hostwait) {
        g_hostwait = 1; stale_write(); L("phoned %s installed: it takes over once the game closes", ver);
        notify("FruitBasket updated: close the game to finish the update");   // (it can't take over mid-game: say so, not just in the store)
    }
    if (newer && g_pid <= 0) handoff("installed");   // (taken over: the owner check below ends this one)
    if (!newer && g_hostwait) { g_hostwait = 0; stale_write(); }
}

// A phoned FruitBasket just installed (its package's app.elf is new) takes over while FruitBasket is still installing
// its own update: putting the built-in FruitBasket app there at the same moment made FruitBasket's save fail
// ("Couldn't save FruitBasket"). Then it waits STORE_WAIT s and checks again: by then it's usually that same build.
#define STORE_WAIT 20.0
static double g_store_at;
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
    if (!r) fb_put(FB_APPS "/fruitbasket/pending", "", 0);   // a running older copy is replaced as its own update is (pending_live / pending_apply)
}

// FruitBasket updated from inside itself: it keeps running the old build while it's open. When the game closes or
// restarts, the old copy stops and apps_launch starts the new one. While the game runs, the new one is sent 3 s after
// you left FruitBasket (pending_live): it takes the owner token and the old run exits, so it re-registers in one step as
// any updated app (stopping first, as before, emptied the phone's app list for a few seconds while FruitBasket's
// screen was still loaded: that crashed the game once). A new build shows at once with its own root name (PH_REG_TAGGED)
static void pending_apply(const char *why);
static void pending_live(double t) {
    static double tseen, t0; struct stat st;
    if (!t0) t0 = t;
    if (g_pid <= 0) { if (t - t0 > 2 && !stat(FB_APPS "/" APP_FB "/pending", &st)) pending_apply("the game isn't running"); return; }   // (stop + restart: safe without a game)
    if (g_active >= 0 && !strcmp(A[g_active].slug, APP_FB)) tseen = t;
    if (!g_gridseen) return;   // (just took over: FruitBasket may be open, it isn't known yet. Swapping it under the player left the
                               // phone stuck in it, Circle greyed out: wait for the home grid, else for the game to close)
    if (t - tseen < 3 || g_pid <= 0 || stat(FB_APPS "/" APP_FB "/pending", &st) || !app_find(APP_FB)) return;
    unlink(FB_APPS "/" APP_FB "/pending");
    int r = elf_send(FB_APPS "/" APP_FB "/app.elf");
    if (r) { L("FruitBasket app: sending its update failed (%d): it takes over when the game closes", r); fb_put(FB_APPS "/" APP_FB "/pending", "", 0); tseen = t + 600; return; }
    L("FruitBasket app: its update sent (you left it)");
}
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
    if (handoff("start")) { if (g_f) fclose(g_f); return 0; }   // a newer phoned is installed: it runs instead
    const char *version = FB_LEONIDA_PROFILE ? PHONED_VERSION " apps code live\n" : PHONED_VERSION " hot apps nc code data live\n";
    fb_put(PDIR "/version", version, strlen(version));
    if (FB_LEONIDA_PROFILE) {
        unlink(PDIR "/nc");
        L("Leonida profile: closed-phone native calls and automatic host handover disabled");
    }
    unlink(PDIR "/stale");
    { char c[64]; int n = snprintf(c, sizeof c, "ctl %#llx %08x\n", (unsigned long long)CTL, CTL_LAYOUT); fb_put(FB_CTL_FILE, c, (size_t)n); }   // (apps: fbutil.h fb_ctl)
    ids_load();
    { struct stat hs; if (!stat(HOSTPKG "/app.elf", &hs) && time(NULL) - hs.st_mtime < 30) { g_store_at = phone_now() + STORE_WAIT; L("just installed: checking the FruitBasket app in %.0f s", STORE_WAIT); } else store_ensure(); }
    guard_load();
    char tok[48]; snprintf(tok, sizeof tok, "phoned %d-%.6f", (int)getpid(), phone_now());
    { FILE *o = fopen(OWNER, "w"); if (o) { fputs(tok, o); fclose(o); } }
    { FILE *o = fopen("/data/gta6-fm/phoned.owner", "r+"); if (o) { fputs(tok, o); fclose(o); } }   // a pre-0.1 host: exits
    g_sock = socket(AF_INET, SOCK_DGRAM, 0);
    { int one = 1; setsockopt(g_sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
      int rb = 4 << 20; setsockopt(g_sock, SOL_SOCKET, SO_RCVBUF, &rb, sizeof rb);   // a screen's chunks come faster than one loop (up to 20 ms)
      struct sockaddr_in a; memset(&a, 0, sizeof a); a.sin_family = AF_INET; a.sin_port = htons(PH_PORT); a.sin_addr.s_addr = htonl(0x7f000001);
      for (int i = 0; i < 50 && bind(g_sock, (struct sockaddr *)&a, sizeof a); i++) usleep(100000);   // an older host may still hold the port
    }
    int state = 0; uint32_t wseen = 0, eseen = 0, lastcalls = 0, hits[NFILES + 1] = {0}; double towner = 0, tseen = 0, tlog = 0, t0 = phone_now(), tlaunch = 0; int ready = 0;
    double full_tick = 0;
    struct stat st;
    while (stat(PDIR "/stop", &st)) {
        int fast = state == 2 && g_active >= 0 && live_page_visible(&A[g_active]);
        { int pend = 0; for (int i = 0; i < NV; i++) pend |= (g_iset[i] && !g_isent[i]) || (g_tset[i] && !g_tsent[i]);
          if (pend) usleep(1000);
          else { struct pollfd pf = { g_sock, POLLIN, 0 }; poll(&pf, 1, fast ? 4 : state == 2 ? 20 : 5); } }   // an app's values wake it at once
        PROF_BEGIN();
        double t = phone_now();
        net_poll(t);
        foreground_pad_tick();
        live_picture_tick(live_now());
        // Run the usual host work at its usual cadence. Between those passes,
        // a visible live page only needs input and complete picture delivery.
        if (fast && t >= full_tick && t - full_tick < 0.020) continue;
        full_tick = t;
        apps_timeout(t); apps_write(); PROF(0);
        if (t - t0 > 3 && t - tlaunch > 2) { tlaunch = t; apps_launch(t); }   // (3 s: running apps register first)
        host_tick(t); pending_live(t); PROF(1);
        if (g_store_at && t >= g_store_at) { g_store_at = 0; store_ensure(); }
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
                live_pictures_reset();
                g_gpend = 0;   // a pending refresh belongs to the previous game process
                g_pid = p; state = 0; g_mstate = g_mreg = g_gstate = 0; memset(g_ust, 0, sizeof g_ust);
                g_mretry = g_mcan = g_gretry = 0; memset(g_uretry, 0, sizeof g_uretry); memset(g_ucan, 0, sizeof g_ucan); g_htype = g_gobj = g_goff = g_gity = g_gbty = 0;
                g_gbusy = g_focus = 0; g_ngo = 0; g_gdirty = 1; g_tab3 = -2; g_alt = 0; g_page = 0; g_vpage = g_vtab = 0; g_armed = -1; g_active = -1; g_inapp = g_held = g_onpage = 0; memset(g_iset, 0, sizeof g_iset); memset(g_tset, 0, sizeof g_tset);
                set_int(3, 0); card_update();   // values again for the new session
                for (int k = 0; k < PH_MAXAPPS; k++) if (A[k].used) reply(&A[k], &A[k].addr, PH_ACK, A[k].slug, A[k].token);   // apps: the game changed (ack.game: PHONE_EV_GAME) now, not at their next ping
                seen_reset(); if (p < 0) pending_apply("the game closed");   // (with a game: pending_live, once you left FruitBasket)
                if (p < 0) continue;
                g_cr3 = proc_cr3(p); L("game %d found", (int)p); if (!g_cr3) { L("no page tables yet"); g_pid = -1; continue; }
                guard_check();   // (the last session's dump, if it came after its last check: before we hook this one)
                if (g_guard) { L("game %d: not hooked (crash guard: reboot first)", (int)p); state = 4; } else { g_twfrom = time(NULL); g_twatch = (time_t)1 << 62; }   // watched while it runs
            }
        }
        PROF(2); guard_tick(t); PROF(3);
        if (g_pid < 0) continue;
        if (state == 0) {
            int r = install();
            if (r == 0) { state = 1; eseen = rdw(EIDX); wseen = 0; memset(hits, 0, sizeof hits); seen_load(); onscr_match(); }
            else if (r == -2) state = 4;
            continue;
        }
        if (state >= 3) continue;   // 3: fill failed after install. 4: refused before install, leave hooks alone.
        if (phone_trigger("areafull")) { apps_unplace(); g_abump = TOTAL + APPAREA - 64; g_tab3 = -2; L("areafull (test): the app area counts as full"); }   // the next screen shown moves to a new buffer
        if (phone_trigger("killgame")) { L("killgame: ending game process %d (rc %d)", (int)g_pid, kill(g_pid, SIGKILL)); continue; }
        if (state == 2) edit_poll();      // first: a load is waiting on it
        wk_poll(&wseen); PROF(4); model_tick(t); ui_tick(t); nc_tick(t); PROF(5); grid_learn(t); grid_tick(t); PROF(6); pics_tick(t); PROF(7);
        if (g_rollreq && state == 2) { g_rollreq = 0; if (!area_roll()) state = 1; }   // the app area is full (place_screen)
        if (state == 1) {   // the buffer comes with the game's next file load: until then everything else runs as usual (events,
            int r = fill();  // values, focus; screens and pages check the buffer themselves), not just the model and grid steps
            if (r == 0) { state = 2; if (g_active >= 0) screen_switch(g_active); } else if (r < 0) { state = 3; continue; } }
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
        if (t - tlog > 60) { tlog = t; uint32_t c = rdw(CALLS); L("alive: %u file loads (+%u), grid appends %u (arrays grown %u)", c, c >= lastcalls ? c - lastcalls : c, rdw(GCNT), rdw(GROWN)); lastcalls = c; }
        uint32_t ei = rdw(EIDX);
        if (ei - eseen > 64) eseen = ei - 64;
        for (; eseen != ei; eseen++) {
            uint32_t e4[4]; if (dr(EENT + (eseen & 63) * 16, e4, 16)) continue;
            if (e4[0] == CELLPHONE) on_event(e4);
        }
        PROF(8); focus_tick(t); fpage_tick(t); PROF(9);
        if (g_active >= 0) screen_switch(g_active);   // no-op while TAB[3] already holds the active app's page
        foreground_pad_tick();
        live_picture_tick(live_now());
        values_sync(); PROF(10); prof_report(t);
    }
    for (int k = 0; k < PH_MAXAPPS; k++) if (A[k].used) { reply(&A[k], &A[k].addr, PH_RESET, A[k].slug, A[k].token); pics_release(&A[k]); }
    if (g_pid > 0 && state >= 1 && state != 4) uninstall();
    L("---- phoned stop"); if (g_f) fclose(g_f);
    return 0;
}
