// fbcode.h - code (and data) space in the game for a payload's own hooks, from FruitBasket's phone host (phoned 0.2+).
//
// The game's code padding (the end of the eboot's .text) is shared by many mods (VI-Patch, frame generation, ...) that
// each pick fixed places in it, so two of them can pick the same bytes. Ask phoned instead: it hands out blocks from
// the free end of another game module's code, keeps a ledger per game process and never gives the same bytes twice.
//
//   int st; uint64_t at = fb_code_alloc("myapp.hook", 120, site, &st);   // 0: no block (st: PH_CODE_*, proto.h)
//
// - The same tag in the same game process gets the same address back (a restarted payload finds its code there).
// - A new block holds ud2 (0f 0b) until you write it - with fb_code_write: phoned writes it for you (below).
// - near: a rel32 hook site (call/jmp cave from there); 0 when the block is reached through absolute pointers.
// - Code must run at any address: rel32 to game code is fixed up when writing (target - (insn_end)), or absolute.
// - Execute-only memory: never read data from the block (it faults); data goes in the game's writable memory.
// Header-only: copy fbcode.h + proto.h into a payload; the FruitBasket SDK's apps have phone_code_alloc (phone.h).
#pragma once
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/time.h>
#include <sys/select.h>
#include <stddef.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include "proto.h"

static int fb_game_seen_;   // the game process phoned last answered for (fb_game_pid)

// one request to phoned, its CODEACK back (asked again 4 times: UDP); 0 = PH_CODE_OK, else PH_CODE_*
static inline int fb_space_ask_(void *q, size_t qn, struct ph_hdr *h, const char *tag, int wait_s, uint64_t *addr) {
    int st = PH_CODE_NOHOST; *addr = 0;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return st;
    struct sockaddr_in me, host; memset(&me, 0, sizeof me); me.sin_family = AF_INET; me.sin_addr.s_addr = htonl(0x7f000001);
    memset(&host, 0, sizeof host); host.sin_family = AF_INET; host.sin_port = htons(PH_PORT); host.sin_addr.s_addr = htonl(0x7f000001);
    struct timeval tv; gettimeofday(&tv, 0);
    h->ver = PH_VER; h->len = (uint16_t)(qn > 0xffff ? 0xffff : qn); h->token = (uint32_t)(tv.tv_usec ^ tv.tv_sec * 1000003u ^ (uint32_t)getpid() << 16);
    strncpy(h->slug, "fbcode", sizeof h->slug - 1);
    if (!bind(s, (struct sockaddr *)&me, sizeof me))
        for (int tries = 0; tries < 4 && st == PH_CODE_NOHOST; tries++) {   // (UDP: asked again; the answer is the same)
            sendto(s, q, qn, 0, (struct sockaddr *)&host, sizeof host);
            for (;;) {
                fd_set rs; FD_ZERO(&rs); FD_SET(s, &rs); struct timeval w = {wait_s, 300000};
                if (select(s + 1, &rs, 0, 0, &w) <= 0) break;
                union { struct ph_hdr h; struct ph_codeack a; } m; memset(&m, 0, sizeof m);
                ssize_t n = recv(s, &m, sizeof m, 0);
                if (n < (ssize_t)sizeof m.h || m.h.token != h->token) continue;
                if (m.h.type == PH_RESET) { st = PH_CODE_OLDHOST; break; }   // a phoned without code space (0.1)
                if (m.h.type == PH_CODEACK && n >= (ssize_t)PH_CODEACK_V1 && !strncmp(m.a.tag, tag, 31)) {
                    st = m.a.status; *addr = m.a.addr;
                    if (n >= (ssize_t)sizeof m.a) fb_game_seen_ = m.a.game;   // (a phoned before 0.2.0's last build: not said)
                    break; }
            }
        }
    close(s); return st;
}
static inline uint64_t fb_space_alloc_(int type, const char *tag, uint32_t len, uint64_t near, int *status) {
    struct ph_code q; memset(&q, 0, sizeof q); q.h.type = (uint8_t)type;
    strncpy(q.tag, tag, sizeof q.tag - 1); q.len = len; q.near = near; uint64_t at;
    int st = fb_space_ask_(&q, sizeof q, &q.h, q.tag, type == PH_DATA ? 1 : 0, &at);   // (data: the first one waits for the game)
    if (status) *status = st; return st == PH_CODE_OK ? at : 0;
}
static inline uint64_t fb_code_alloc(const char *tag, uint32_t len, uint64_t near, int *status) { return fb_space_alloc_(PH_CODE, tag, len, near, status); }
// Data space: len bytes of writable game memory (16-aligned; zeroed when new) for a payload's caves, out of a block of
// the game's own heap (phoned asks the game once per run: needs its always-on hook, "nc" in phoned/version). Same tag,
// same address for the game's run. Never fixed places in the game's .bss: other mods keep their state there.
static inline uint64_t fb_data_alloc(const char *tag, uint32_t len, int *status) { return fb_space_alloc_(PH_DATA, tag, len, 0, status); }
// Write your code: n bytes at off into the block of tag (from fb_code_alloc, this game process). phoned writes them
// through the game's page tables and reads them back - never write game code yourself (a page-table root kept from an
// earlier game process writes nowhere). Each byte replaced must be ud2 filler, what phoned last wrote there, or the
// same byte; to replace an image after phoned restarted, pass the bytes you wrote before as old (else NULL).
// Longer images go in pieces of PH_CODEW_MAX (half with old): write the body first, the jump into it last.
// Returns PH_CODE_OK or PH_CODE_* (PH_CODE_BUSY: other bytes there - not yours; PH_CODE_NOBLOCK: no block of that tag
// in this game process: fb_code_alloc it first).
static inline int fb_code_write(const char *tag, uint32_t off, const void *bytes, uint32_t n, const void *old) {
    static struct ph_codew q; uint32_t step = old ? PH_CODEW_MAX / 2 : PH_CODEW_MAX; int st = PH_CODE_BAD;
    for (uint32_t done = 0; done < n; done += step) {
        uint32_t k = n - done < step ? n - done : step;
        memset(&q, 0, offsetof(struct ph_codew, data)); q.h.type = PH_CODEW; strncpy(q.tag, tag, sizeof q.tag - 1);
        q.off = off + done; q.n = k; q.flags = old ? PH_CODEW_OLD : 0;
        memcpy(q.data, (const uint8_t *)bytes + done, k); if (old) memcpy(q.data + k, (const uint8_t *)old + done, k);
        uint64_t at; st = fb_space_ask_(&q, offsetof(struct ph_codew, data) + (size_t)k * (old ? 2 : 1), &q.h, q.tag, 0, &at);
        if (st != PH_CODE_OK) break;
    }
    return st;
}
// A few bytes (1..64) of the game's read-only data (a vtable entry, a table) changed by phoned: only where the bytes
// are old now (compare and write; the new ones already there: done). Not code (fb_code_write), not writable data (write
// that yourself). One tag owns a range for the game's run (others get PH_CODE_BUSY); write the original bytes back to
// end your patch. PH_CODE_OK or PH_CODE_* (PH_CODE_RANGE: not in the game's read-only data).
static inline int fb_rodata_write(const char *tag, uint64_t addr, const void *bytes, const void *old, uint32_t n) {
    struct ph_rodataw q; memset(&q, 0, sizeof q); q.h.type = PH_RODATAW; strncpy(q.tag, tag, sizeof q.tag - 1);
    if (!n || n > PH_RODATA_MAX || !bytes || !old) return PH_CODE_BAD;
    q.addr = addr; q.n = n; memcpy(q.data, bytes, n); memcpy(q.old, old, n);
    uint64_t at; return fb_space_ask_(&q, sizeof q, &q.h, q.tag, 0, &at);
}
// The game process phoned's last answer was for (0: none, or a phoned that doesn't say): a payload that keeps game
// addresses compares it with the one it had (FruitBasket's apps: phone_game_pid, PHONE_EV_GAME)
static inline int fb_game_pid(void) { return fb_game_seen_; }
// The control block's address (proto.h FB_CTL_FILE): the native-call block is at fb_ctl() + FB_NC_*. 0 = a phoned
// that doesn't say (0.2.2 or older: its block is the game's own memory - make no native calls), or none running.
static inline uint64_t fb_ctl(void) {
    char b[64] = {0}; int fd = open(FB_CTL_FILE, O_RDONLY); if (fd < 0) return 0;
    ssize_t n = read(fd, b, sizeof b - 1); close(fd); if (n <= 4 || memcmp(b, "ctl ", 4)) return 0;
    uint64_t a = 0; for (const char *c = b + 4 + (b[4] == '0' && (b[5] == 'x' || b[5] == 'X') ? 2 : 0); ; c++) {
        int d = *c >= '0' && *c <= '9' ? *c - '0' : *c >= 'a' && *c <= 'f' ? *c - 'a' + 10 : *c >= 'A' && *c <= 'F' ? *c - 'A' + 10 : -1;
        if (d < 0) break; a = a << 4 | (uint64_t)d; }
    return a;
}
static inline const char *fb_code_err(int st) {
    switch (st) {
    case PH_CODE_OK: return "ok"; case PH_CODE_NOGAME: return "the game isn't running"; case PH_CODE_NOPOOL: return "no space (another game build, or for data: phoned's always-on hook isn't running)";
    case PH_CODE_FULL: return "no room left"; case PH_CODE_FAR: return "out of rel32 reach of the hook site"; case PH_CODE_BAD: return "bad request";
    case PH_CODE_NOBLOCK: return "no block of that tag in this game (allocate it first)"; case PH_CODE_BUSY: return "other bytes there (not filler or yours: pass the old bytes)";
    case PH_CODE_WRITE: return "the write didn't take"; case PH_CODE_RANGE: return "not in the game's read-only data";
    case PH_CODE_OLDHOST: return "phoned is older than FruitBasket 0.2"; default: return "phoned not running"; }
}
