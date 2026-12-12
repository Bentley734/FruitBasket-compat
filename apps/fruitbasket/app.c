// FruitBasket: the app store (see layout.py). Sources are Debian-style repos, as Cydia's: <url>Release (Label: the
// source's name) and <url>Packages (one stanza per app: Package (slug), Name, Version, Date, Description, Changes,
// Filename (relative to <url>), Size, SHA256). The default source, then one URL per line of /data/fruitbasket/sources.txt.
// Each source's last good lists are kept in /data/fruitbasket/cache. Installing: download, check size and SHA-256,
// write apps/<slug>/app.elf + app.json (temporary file, then rename), start it through the ELF loader. Network work runs
// on a thread; the lists are redrawn on the main thread.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <pthread.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include "phone.h"
#include "proto.h"
#include "app_gen.h"
#include "net.h"
#include "sha256.h"
#include "fbutil.h"
#define vercmp fb_vercmp
#define json_str fb_json_str

#define DEFAULT_SOURCE "https://github.com/hadobedo/FruitBasket-repo"
#define SOURCES FB_ROOT "/sources.txt"
#define CACHE   FB_ROOT "/cache"
#define ICONS   CACHE "/icons"                 // <sha256>.bc7: the repos' app icons (ICON_SIZE bytes; <slug>_<version>.bc7 from a repo without IconSHA256)
#define ICON_SIZE 16384
#define ROWS    6                       // layout.py ROWS (rows 0-2 in TEXT(0) / TEXT(1), 3-5 in TEXT(4) / TEXT(5): a text is 511 bytes)
#define MAXPKG  128
#define MAXSRC  8
#define MAXINST 64
#define LIST_MAX (1u << 20)
#define ELF_MAX  (32u << 20)
// text widths in layout units (layout.py): the list's columns, the details page's name and the line under it
#define LIST_PT  34                     // LIST_PT
#define COL_W    652                    // W - TX - pt(15)
#define NAME_PT  54                     // DETAIL_PT
#define NAME_W   602                    // W - DX - pt(15)
#define META_PT  35                     // META_PT (the line under the name)
#define INC_SUB_PT 32                   // layout.py SPT (the INCLUDES row's dim lines)
#define INC_SUB_W  783                  // W - 2 * pt(15)
#define BODY_PT  38                     // BODY_PT (the details' text)
#define BODY_W   784                    // W - 2 * pt(15)
#define BODY_LINES 10                   // BODY_LINES

struct pkg { char slug[24], name[48], version[16], date[16], desc[96], changes[128], file[160], sha[65], icon[160], iconsha[65], kind[12], depends[96], start[8], stop[8], restart[12], running[128], update[12]; uint32_t size; int src; };   // kind: "payload" or an app
static void icon_cached(const struct pkg *p, char *o, size_t n) {   // where a package's icon is cached
    if (p->iconsha[0]) snprintf(o, n, ICONS "/%.64s.bc7", p->iconsha); else snprintf(o, n, ICONS "/%s_%s.bc7", p->slug, p->version); }
struct src { char url[200], shown[200], name[48]; int err; };   // url: what is fetched; shown: as written
struct inst { char slug[24], name[48], version[16], depends[96], running[128]; uint32_t size; int payload, sent; };   // sent: on the phone without an app.elf (sent straight to the ELF loader: phoned/apps); size unknown

// ---- shared with the worker thread (g_mu) ----
#define VP(v) (*(v) >= '0' && *(v) <= '9' ? "v" : ""), (v)   // "v0.1"; a name (test32) as is
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static struct pkg g_pkg[MAXPKG]; static int g_npkg;
static struct src g_src[MAXSRC]; static int g_nsrc;
static char g_status[200], g_subject[24], g_fail[24]; static double g_status_t;   // the app the status is about (its details page shows it); the last install that failed
static volatile int g_busy, g_dirty; static volatile uint32_t g_got, g_total;
static struct pkg g_job; static int g_job_install;
static volatile int g_failed; static time_t g_srcmtime;
static int sources_changed(void) { struct stat st; time_t m = stat(SOURCES, &st) ? 0 : st.st_mtime; int c = m != g_srcmtime; g_srcmtime = m; return c; }

static void status(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
static void status(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); pthread_mutex_lock(&g_mu); vsnprintf(g_status, sizeof g_status, fmt, ap); g_status_t = phone_now(); g_dirty = 1;
    pthread_mutex_unlock(&g_mu); va_end(ap); phone_log("status: %s", g_status);
}
static void copy(char *d, size_t n, const char *s) { snprintf(d, n, "%s", s); }

// ---- sources ----
static uint32_t fnv(const char *s) { uint32_t h = 2166136261u; while (*s) h = (h ^ (uint8_t)*s++) * 16777619u; return h; }
static void add_source(const char *u) {
    while (*u == ' ' || *u == '\t') u++;
    if (!*u || *u == '#' || g_nsrc == MAXSRC) return;
    char url[200]; snprintf(url, sizeof url, "%s%s", strstr(u, "://") ? "" : "https://", u);
    size_t n = strlen(url); while (n && (url[n - 1] == ' ' || url[n - 1] == '\r' || url[n - 1] == '\n')) url[--n] = 0;
    while (n && url[n - 1] == '/') url[--n] = 0;
    char shown[200]; const char *h = strstr(url, "://") + 3; copy(shown, sizeof shown, h);
    // a GitHub repo page (github.com/<user>/<repo>[/tree/<branch>]): its files, from raw.githubusercontent.com
    // (HEAD: the default branch)
    char own[64], rep[64], br[64] = "HEAD", raw[200];
    if (!strncasecmp(h, "github.com/", 11) && sscanf(h + 11, "%63[^/]/%63[^/]/tree/%63[^/]", own, rep, br) >= 2) {
        size_t r = strlen(rep); if (r > 4 && !strcmp(rep + r - 4, ".git")) rep[r - 4] = 0;
        snprintf(raw, sizeof raw, "https://raw.githubusercontent.com/%s/%s/%s/", own, rep, br); copy(url, sizeof url, raw);
    } else { n = strlen(url); if (n < sizeof url - 1) { url[n++] = '/'; url[n] = 0; } }
    for (int i = 0; i < g_nsrc; i++) if (!strcmp(g_src[i].url, url)) return;
    struct src *s = &g_src[g_nsrc++]; memset(s, 0, sizeof *s); copy(s->url, sizeof s->url, url); copy(s->shown, sizeof s->shown, shown);
    copy(s->name, sizeof s->name, shown);   // until its Release names it
    if (g_nsrc == 1) copy(s->name, sizeof s->name, "Nick's FruitBasket Repo");   // (the default source comes first)
}
static void load_sources(void) {
    g_nsrc = 0; add_source(DEFAULT_SOURCE);
    FILE *f = fopen(SOURCES, "r"); char line[256];
    if (f) { while (fgets(line, sizeof line, f)) add_source(line); fclose(f); }
    else if ((f = fopen(SOURCES, "w"))) { fputs("# FruitBasket sources: one repo URL per line (the default repo is always used)\n", f); fclose(f); }
}

// ---- Packages / Release: "Key: value" lines, a blank line between stanzas ----
static int field(const char *line, const char *key, char *out, size_t n) {
    size_t k = strlen(key);
    if (strncasecmp(line, key, k) || line[k] != ':') return 0;
    line += k + 1; while (*line == ' ') line++;
    size_t m = strcspn(line, "\r\n"); if (m >= n) m = n - 1; memcpy(out, line, m); out[m] = 0; return 1;
}
static int parse_packages(char *text, int src, struct pkg *out, int max) {
    int n = 0; struct pkg p; memset(&p, 0, sizeof p); char num[24];
    for (char *line = text; line && n < max; ) {
        char *nl = strchr(line, '\n'); if (nl) *nl = 0;
        if (!line[strspn(line, " \t\r")]) {     // end of a stanza
            if (p.slug[0] && p.version[0] && p.file[0]) { if (!p.name[0]) copy(p.name, sizeof p.name, p.slug); p.src = src; out[n++] = p; }
            memset(&p, 0, sizeof p);
        } else if (field(line, "Package", p.slug, sizeof p.slug) || field(line, "Name", p.name, sizeof p.name) ||
                   field(line, "Version", p.version, sizeof p.version) || field(line, "Date", p.date, sizeof p.date) ||
                   field(line, "Description", p.desc, sizeof p.desc) || field(line, "Changes", p.changes, sizeof p.changes) ||
                   field(line, "Filename", p.file, sizeof p.file) || field(line, "SHA256", p.sha, sizeof p.sha) ||
                   field(line, "Icon", p.icon, sizeof p.icon) || field(line, "IconSHA256", p.iconsha, sizeof p.iconsha) || field(line, "Kind", p.kind, sizeof p.kind) ||
                   field(line, "Depends", p.depends, sizeof p.depends) || field(line, "Start", p.start, sizeof p.start) || field(line, "Stop", p.stop, sizeof p.stop) || field(line, "Restart", p.restart, sizeof p.restart) ||
                   field(line, "Running", p.running, sizeof p.running) || field(line, "Update", p.update, sizeof p.update)) {}
        else if (field(line, "Size", num, sizeof num)) p.size = (uint32_t)strtoul(num, NULL, 10);
        if (nl) *nl = '\n';
        line = nl ? nl + 1 : NULL;
        if (!line && p.slug[0] && n < max && p.version[0] && p.file[0]) { if (!p.name[0]) copy(p.name, sizeof p.name, p.slug); p.src = src; out[n++] = p; }
    }
    for (int i = 0; i < n; i++)    // a slug is a folder name: [a-z0-9_]
        for (char *c = out[i].slug; *c; c++) if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_')) { out[i--] = out[--n]; break; }
    return n;
}

// ---- files ----
static char *slurp(const char *path, size_t max) { return fb_slurp(path, max, NULL); }
static int host_has(const char *word) {   // the running phoned's abilities (phoned/version: "<version> hot apps", host.c)
    char *v = slurp(FB_ROOT "/phoned/version", 128), *sv = NULL; int has = 0;
    if (v) { strtok_r(v, " \n", &sv); for (char *w; !has && (w = strtok_r(NULL, " \n", &sv)); ) has = !strcmp(w, word); free(v); }
    return has;
}
static int host_hot(void) { return host_has("hot"); }     // phoned: a newer one takes over while the game runs
static int host_apps(void) { return host_has("apps"); }   // app updates show at once; FruitBasket's own once you leave it
static int host_live(void) { return host_has("live"); }   // payloads marked Update: live are swapped mid-game
static int live_payload(const char *upd) { return !strcmp(upd, "live") && host_live(); }   // swapped mid-game (host.c payload_update)
#define put fb_put
static void json_put(FILE *f, const char *key, const char *v, int last) {
    fprintf(f, " \"%s\": \"", key); for (; *v; v++) { if (*v == '"' || *v == '\\') fputc('\\', f); if ((unsigned char)*v >= ' ') fputc(*v, f); }
    fprintf(f, "\"%s\n", last ? "" : ",");
}

static void release_name(struct src *s) {   // the cached Release's Label (or Origin) names the source
    char cr[96], nm[48] = ""; snprintf(cr, sizeof cr, CACHE "/%08x.Release", fnv(s->url));
    char *rel = slurp(cr, 64 * 1024);
    for (char *l = rel; l && *l; ) { if (field(l, "Label", nm, sizeof nm) || (!nm[0] && field(l, "Origin", nm, sizeof nm))) {} char *e = strchr(l, '\n'); l = e ? e + 1 : NULL; }
    if (nm[0]) copy(s->name, sizeof s->name, nm);
    free(rel);
}

// ---- the worker: refresh the lists, or install one app ----
static int napps_of(const struct pkg *all, int n, int src);
static void refresh(void) {
    static struct pkg all[MAXPKG]; int n = 0, failed = 0; char failname[48] = "";
    pthread_mutex_lock(&g_mu); load_sources(); struct src srcs[MAXSRC]; int ns = g_nsrc; memcpy(srcs, g_src, sizeof srcs); pthread_mutex_unlock(&g_mu);
    mkdir(FB_ROOT, 0777); mkdir(CACHE, 0777);
    for (int i = 0; i < ns; i++) {
        char url[256], cp[96], cr[96]; uint8_t *b; size_t len;
        snprintf(cp, sizeof cp, CACHE "/%08x.Packages", fnv(srcs[i].url)); snprintf(cr, sizeof cr, CACHE "/%08x.Release", fnv(srcs[i].url));
        status("Checking %s\xe2\x80\xa6", srcs[i].name);
        snprintf(url, sizeof url, "%sRelease", srcs[i].url);
        if (!net_get(url, &b, &len, 64 * 1024, NULL)) { put(cr, b, len); free(b); }
        snprintf(url, sizeof url, "%sPackages", srcs[i].url);
        int r = net_get(url, &b, &len, LIST_MAX, NULL);
        if (!r) { put(cp, b, len); free(b); }
        srcs[i].err = r;
        if (r) { failed++; copy(failname, sizeof failname, srcs[i].name); phone_log("source %s: %d (%s)", srcs[i].url, r, net_why); }
        release_name(&srcs[i]);
        char *txt = slurp(cp, LIST_MAX);      // the fresh list, or the last good one
        if (txt) { n += parse_packages(txt, i, all + n, MAXPKG - n); free(txt); }
    }
    pthread_mutex_lock(&g_mu); memcpy(g_pkg, all, n * sizeof *all); g_npkg = n; memcpy(g_src, srcs, sizeof srcs); g_nsrc = ns; pthread_mutex_unlock(&g_mu);
    mkdir(CACHE, 0777); mkdir(ICONS, 0777);
    for (int i = 0; i < n; i++) {   // the icons not cached yet (by hash: fetched once, until the repo's IconSHA256 changes)
        char ip[128], url[400]; struct stat st; uint8_t *b; size_t len;
        if (!all[i].icon[0]) continue;
        icon_cached(&all[i], ip, sizeof ip); if (!stat(ip, &st)) continue;
        snprintf(url, sizeof url, "%s%s", srcs[all[i].src].url, all[i].icon);
        if (!net_get(url, &b, &len, ICON_SIZE, NULL)) {
            char h[65] = ""; struct sha256 s; sha256_init(&s); sha256_update(&s, b, len); sha256_hex(&s, h);
            if (len == ICON_SIZE && (!all[i].iconsha[0] || !strcasecmp(h, all[i].iconsha))) put(ip, b, len);
            else phone_log("icon %s: %zu bytes, sha256 %s (expected %s)", url, len, h, all[i].iconsha);
            free(b); }
    }
    if (n) {   // the cached icons no listed app shows any more (an older version's, a source removed)
        DIR *d = opendir(ICONS); struct dirent *e; char ip[128], want[128];
        while (d && (e = readdir(d))) { if (e->d_name[0] == '.') continue; snprintf(ip, sizeof ip, ICONS "/%s", e->d_name); int used = 0;
            for (int i = 0; i < n && !used; i++) if (all[i].icon[0]) { icon_cached(&all[i], want, sizeof want); used = !strcmp(want, ip); }
            if (!used) unlink(ip); }
        if (d) closedir(d);
    }
    g_dirty = 1;
    time_t t = time(NULL); struct tm tm; localtime_r(&t, &tm);
    g_failed = failed; int na = napps_of(all, n, -1);
    if (failed == ns) status("Offline: %s%s. Showing the saved list", failname, failed > 1 ? " and others" : "");
    else if (failed) status("%d app%s \xc2\xb7 %s%s offline \xc2\xb7 checked %02d:%02d", na, na == 1 ? "" : "s", failname, failed > 1 ? " and others" : "", tm.tm_hour, tm.tm_min);
    else status("%d app%s \xc2\xb7 up to date \xc2\xb7 checked %02d:%02d", na, na == 1 ? "" : "s", tm.tm_hour, tm.tm_min);
}
static int launch(const char *elf) {       // to the ELF loader on 127.0.0.1:9021
    char *b = NULL; FILE *f = fopen(elf, "rb"); long n = 0;
    if (f) { fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET); b = n > 0 ? malloc(n) : NULL; if (b && fread(b, 1, n, f) != (size_t)n) { free(b); b = NULL; } fclose(f); }
    if (!b) return -1;
    int s = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_port = htons(9021); a.sin_addr.s_addr = htonl(0x7f000001);
    int r = s < 0 || connect(s, (struct sockaddr *)&a, sizeof a) ? -1 : 0;
    for (long o = 0; !r && o < n; ) { ssize_t w = write(s, b + o, n - o); if (w <= 0) r = -1; else o += w; }
    if (s >= 0) { close(s); } free(b); return r;
}
static void write_appjson(const struct pkg *p, const char *dir, const char *h, const char *url) {   // its package's fields
    char jp[128], jt[128]; snprintf(jp, sizeof jp, "%s/app.json", dir); snprintf(jt, sizeof jt, "%s/app.json.tmp", dir);
    FILE *f = fopen(jt, "w");
    if (f) { fputs("{\n", f); json_put(f, "name", p->name, 0); json_put(f, "slug", p->slug, 0); json_put(f, "version", p->version, 0);
             json_put(f, "description", p->desc, 0); if (p->kind[0]) json_put(f, "kind", p->kind, 0);
             if (p->start[0]) json_put(f, "start", p->start, 0); if (p->stop[0]) json_put(f, "stop", p->stop, 0); if (p->restart[0]) json_put(f, "restart", p->restart, 0); if (p->running[0]) json_put(f, "running", p->running, 0); if (p->depends[0]) json_put(f, "depends", p->depends, 0);
             if (p->update[0]) json_put(f, "update", p->update, 0);
             json_put(f, "sha256", h, 0); json_put(f, "source", url, 1); fputs("}\n", f); fclose(f); rename(jt, jp); }
}
static int install_one(const struct pkg *p) {   // 0: installed
    char url[400], dir[96], path[128]; uint8_t *b; size_t len;
    pthread_mutex_lock(&g_mu); snprintf(url, sizeof url, "%s%s", g_src[p->src].url, p->file); pthread_mutex_unlock(&g_mu);
    g_got = 0; g_total = p->size ? p->size : 1;
    status("Downloading %s %s", p->name, p->version);   // (the details page adds the percentage)
    int r = net_get(url, &b, &len, ELF_MAX, &g_got);
    if (r) { phone_log("%s: %d (%s)", url, r, net_why); status("Download failed: %s (%s %d). Try again later", p->name, r > 0 ? "HTTP" : "error", r); return -1; }
    char h[65] = ""; struct sha256 s; sha256_init(&s); sha256_update(&s, b, len); sha256_hex(&s, h);
    if ((p->size && len != p->size) || (p->sha[0] && strcasecmp(h, p->sha)) || len < 4 || memcmp(b, "\x7f" "ELF", 4)) {
        phone_log("%s: %zu bytes, sha256 %s (expected %u, %s)", url, len, h, p->size, p->sha);
        status("Download failed: %s didn't match its source. Try again later", p->name); free(b); return -1;
    }
    status("Installing %s %s\xe2\x80\xa6", p->name, p->version);
    snprintf(dir, sizeof dir, FB_APPS "/%s", p->slug); mkdir(FB_ROOT, 0777); mkdir(FB_APPS, 0777); mkdir(dir, 0777);
    snprintf(path, sizeof path, "%s/app.elf", dir);
    if (put(path, b, len)) {   // (phoned may have just put the same build there: a new phoned installs the FruitBasket app it carries)
        char have[65] = ""; size_t hl = 0; uint8_t *hb = (uint8_t *)fb_slurp(path, ELF_MAX, &hl);
        if (hb) { struct sha256 s2; sha256_init(&s2); sha256_update(&s2, hb, hl); sha256_hex(&s2, have); free(hb); }
        if (strcasecmp(have, h)) { free(b); status("Couldn't save %s", p->name); return -1; }
        phone_log("%s: already there (saved by phoned)", path);
    }
    free(b);
    char jp[128]; write_appjson(p, dir, h, url);
    snprintf(jp, sizeof jp, "%s/disabled", dir); unlink(jp);
    { char ip[128]; icon_cached(p, ip, sizeof ip); size_t il = 0; uint8_t *ib = (uint8_t *)fb_slurp(ip, ICON_SIZE, &il);
      snprintf(jp, sizeof jp, "%s/icon.bc7", dir); if (ib && il == ICON_SIZE) put(jp, ib, il); free(ib); }
    phone_log("installed %s %s (%zu bytes, sha256 %s)", p->slug, p->version, len, h);
    if (!strcmp(p->kind, "host")) {   // phoned itself: the running one hands over to it once the game isn't running (host.c host_tick)
        status("%s %s installed \xc2\xb7 %s", p->name, p->version, !strcmp(p->restart, "required") ? "close the game to finish" : host_hot() ? "it takes over now" : "it takes over when the game closes");
        return 0;
    }
    if (!strcmp(p->kind, "payload")) {   // phoned starts it once a boot (<dir>/booted); "boot": not mid-game, from the next boot on
        // (already running - sent by hand, or by an older install: only the package is new; launch() is 0 when sent)
        // (phoned sees app.elf changed under the running copy: it restarts it once the game isn't running - host.c payload_update)
        if (fb_running(p->running)) { status("%s %s installed \xc2\xb7 %s", p->name, p->version, live_payload(p->update) ? "it updates now" : p->stop[0] || p->update[0] ? "close the game to finish" : "it updates the next time it starts"); return 0; }
        if (strcmp(p->start, "boot") && !launch(path)) { char t[32]; int n = snprintf(t, sizeof t, "%ld\n", fb_boot_time()); snprintf(jp, sizeof jp, "%s/booted", dir); put(jp, t, (size_t)n); fb_started_put(dir, path, h); }
        return 0;
    }
    if (!strcmp(p->slug, APP_SLUG)) {   // itself: phoned starts the new build when the game closes or restarts (host.c pending_apply)
        snprintf(jp, sizeof jp, "%s/pending", dir); FILE *f = fopen(jp, "w"); if (f) fclose(f);
        status("%s %s installed \xc2\xb7 %s", p->name, p->version, host_apps() ? "it updates once you leave it" : "restart the game to use it"); return 0;
    }
    if (launch(path)) status("%s %s installed \xc2\xb7 it starts with FruitBasket", p->name, p->version);
    else status("%s %s installed", p->name, p->version);
    return 0;
}
static int newest(const char *slug, struct pkg *out) {   // the newest version of a package in the lists
    int ok = 0; pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_npkg; i++) if (!strcmp(g_pkg[i].slug, slug) && (!ok || vercmp(g_pkg[i].version, out->version) > 0)) { *out = g_pkg[i]; ok = 1; }
    pthread_mutex_unlock(&g_mu); return ok;
}
// FruitBasket's Includes is FruitBasket system (phoned): shown in its row and on its page, updated with it, not listed apart
static const char *deps_for(const char *slug, const char *deps) { return !deps[0] && !strcmp(slug, APP_SLUG) ? "phoned" : deps; }
static void install_deps(const struct pkg *p);
static void install(const struct pkg *p) { g_fail[0] = 0; install_deps(p); }
static void install_deps(const struct pkg *p) {   // its Depends first (if missing or older), then the package
    char deps[96], names[160] = ""; copy(deps, sizeof deps, deps_for(p->slug, p->depends));
    for (char *d = strtok(deps, ", "); d; d = strtok(NULL, ", ")) {
        struct pkg q; char jp[128], have[24] = ""; snprintf(jp, sizeof jp, FB_APPS "/%s/app.json", d);
        char *j = slurp(jp, 8192); json_str(j, "version", have, sizeof have); free(j);
        if (!strcmp(d, "phoned")) { char run[24] = ""; char *v = slurp(FB_ROOT "/phoned/version", 64); if (v) { sscanf(v, "%23s", run); free(v); }   // (the running one: sent by hand)
                                    if (run[0] && (!have[0] || vercmp(run, have) > 0)) copy(have, sizeof have, run);
                                    if (!newest(d, &q)) continue; }   // (a source without it: not needed)
        if (!newest(d, &q)) { copy(g_fail, sizeof g_fail, p->slug); status("%s needs %s, which isn't in your sources", p->name, d); return; }
        { char hs[65] = ""; j = slurp(jp, 8192); json_str(j, "sha256", hs, sizeof hs); free(j);   // (same version, a different build: installed again)
          if (have[0] && (vercmp(have, q.version) > 0 || (!vercmp(have, q.version) && (!hs[0] || !q.sha[0] || !strcasecmp(hs, q.sha))))) {
              if (strcmp(d, "phoned") && hs[0] && !strcasecmp(hs, q.sha)) {   // the same build: its package's fields again (a name, stop, running changed in the repo)
                  char dir[96], src[400]; snprintf(dir, sizeof dir, FB_APPS "/%s", d); j = slurp(jp, 8192); json_str(j, "source", src, sizeof src); free(j);
                  write_appjson(&q, dir, hs, src); }
              continue; } }
        if (install_one(&q)) { copy(g_fail, sizeof g_fail, p->slug); return; }
        snprintf(names + strlen(names), sizeof names - strlen(names), "%s%s", names[0] ? ", " : "", q.name);
    }
    {   // the app itself unchanged (only a payload was outdated): not downloaded again, its fields refreshed
        char jp[128], hs[65] = "", src[400] = ""; snprintf(jp, sizeof jp, FB_APPS "/%s/app.json", p->slug); char *j = slurp(jp, 8192);
        json_str(j, "sha256", hs, sizeof hs); json_str(j, "source", src, sizeof src); free(j);
        if (names[0] && hs[0] && p->sha[0] && !strcasecmp(hs, p->sha)) {
            char dir[96]; snprintf(dir, sizeof dir, FB_APPS "/%s", p->slug); write_appjson(p, dir, hs, src);
            status("%s updated", names); return; }
    }
    if (install_one(p)) { copy(g_fail, sizeof g_fail, p->slug); return; }
    if (names[0]) status("%s %s installed with %s%s", p->name, p->version, names, !strcmp(p->slug, APP_SLUG) ? host_apps() ? " \xc2\xb7 it updates once you leave it" : " \xc2\xb7 restart the game" : "");
    else if (!strcmp(p->kind, "payload")) status(strcmp(p->start, "boot") ? "%s %s installed \xc2\xb7 running" : "%s %s installed \xc2\xb7 it starts at the next boot", p->name, p->version);
}
static struct pkg g_all[16]; static int g_nall;   // Update All: the apps to update, in order (g_job_install 2)
static void *worker(void *arg) {
    (void)arg;
    if (g_job_install == 2) {
        for (int i = 0; i < g_nall; i++) { g_job = g_all[i]; copy(g_subject, sizeof g_subject, g_job.slug); install(&g_job); if (g_fail[0]) break; }
        if (!g_fail[0]) status(g_nall == 1 ? "1 app updated" : "%d apps updated", g_nall);
    } else if (g_job_install) install(&g_job); else refresh();
    g_busy = 0; g_dirty = 1; return NULL;
}
static int start_job(const struct pkg *p) {
    if (g_busy) { status(g_job_install ? "Wait for %s to finish" : "Wait for the check to finish", g_job.name); return -1; }
    g_job_install = p != NULL; if (p) { g_job = *p; copy(g_subject, sizeof g_subject, p->slug); }
    g_busy = 1; pthread_t t;
    if (pthread_create(&t, NULL, worker, NULL)) { g_busy = 0; status("Couldn't start"); return -1; }
    pthread_detach(t); return 0;
}

// ---- installed apps ----
static struct inst g_inst[MAXINST]; static int g_ninst;
static int by_name(const void *a, const void *b) { return strcasecmp(((const struct inst *)a)->name, ((const struct inst *)b)->name); }
static char g_stale[16][24]; static int g_nstale;   // phoned/stale: updated, waiting for the game to restart / close
static void stale_load(void) {
    g_nstale = 0; char *b = slurp(FB_ROOT "/phoned/stale", 1024), *sv = NULL; if (!b) return;
    for (char *l = strtok_r(b, "\n", &sv); l && g_nstale < 16; l = strtok_r(NULL, "\n", &sv)) copy(g_stale[g_nstale++], 24, l);
    free(b);
}
static int stale(const char *slug) {   // updated, the game still shows the old build (phoned/stale; FruitBasket itself: its pending)
    struct stat st; if (!strcmp(slug, APP_SLUG) && !stat(FB_APPS "/" APP_SLUG "/pending", &st)) return 1;
    for (int i = 0; i < g_nstale; i++) if (!strcmp(g_stale[i], slug)) return 1; return 0; }
static void scan_installed(void) {
    g_ninst = 0; DIR *d = opendir(FB_APPS); struct dirent *e; struct stat st; char p[160];
    while (d && (e = readdir(d)) && g_ninst < MAXINST) {
        if (e->d_name[0] == '.' || strlen(e->d_name) > 23) continue;
        snprintf(p, sizeof p, FB_APPS "/%s/app.elf", e->d_name); if (stat(p, &st)) continue;
        struct inst *in = &g_inst[g_ninst++]; memset(in, 0, sizeof *in); copy(in->slug, sizeof in->slug, e->d_name); in->size = (uint32_t)st.st_size;
        snprintf(p, sizeof p, FB_APPS "/%s/app.json", e->d_name); char *j = slurp(p, 8192);
        json_str(j, "name", in->name, sizeof in->name); json_str(j, "version", in->version, sizeof in->version);
        { char k[16] = ""; json_str(j, "kind", k, sizeof k); in->payload = !strcmp(k, "payload"); }
        json_str(j, "depends", in->depends, sizeof in->depends); json_str(j, "running", in->running, sizeof in->running); free(j);
        if (!in->name[0]) copy(in->name, sizeof in->name, in->slug);
    }
    if (d) closedir(d);
    {   // apps on the phone with no install folder (sent straight to the ELF loader: make send, a test build): phoned/apps
        char *b = slurp(FB_ROOT "/phoned/apps", 4096), *sv = NULL;
        for (char *l = b ? strtok_r(b, "\n", &sv) : NULL; l && g_ninst < MAXINST; l = strtok_r(NULL, "\n", &sv)) {
            char *tab = strchr(l, '\t'), *ver = NULL; if (tab) { *tab++ = 0; if ((ver = strchr(tab, '\t'))) *ver++ = 0; }
            if (!l[0] || strlen(l) > 23) continue;
            int have = 0; for (int i = 0; i < g_ninst; i++) if (!strcmp(g_inst[i].slug, l)) have = 1;
            if (have) continue;
            struct inst *in = &g_inst[g_ninst++]; memset(in, 0, sizeof *in); in->sent = 1;
            copy(in->slug, sizeof in->slug, l); copy(in->name, sizeof in->name, tab && *tab ? tab : l); if (ver) copy(in->version, sizeof in->version, ver);
        }
        free(b);
    }
    {   // phoned: the running one's version (phoned/version), or its installed package's if newer (it takes over later)
        char run[24] = ""; char *v = slurp(FB_ROOT "/phoned/version", 64); if (v) { sscanf(v, "%23s", run); free(v); }
        struct inst *h = NULL; for (int i = 0; i < g_ninst; i++) if (!strcmp(g_inst[i].slug, "phoned")) h = &g_inst[i];
        if (!h && run[0] && g_ninst < MAXINST) { h = &g_inst[g_ninst++]; memset(h, 0, sizeof *h); copy(h->slug, sizeof h->slug, "phoned"); copy(h->name, sizeof h->name, "FruitBasket system"); }
        if (h && run[0] && (!h->version[0] || vercmp(run, h->version) > 0)) copy(h->version, sizeof h->version, run);
    }
    stale_load();
    qsort(g_inst, g_ninst, sizeof *g_inst, by_name);
}
static const struct inst *installed(const char *slug) { for (int i = 0; i < g_ninst; i++) if (!strcmp(g_inst[i].slug, slug)) return &g_inst[i]; return NULL; }
static int has_dep(const char *list, const char *slug) {   // slug in a "Depends:" list ("a, b")
    size_t n = strlen(slug);
    for (const char *s = list; (s = strstr(s, slug)); s += n)
        if ((s == list || s[-1] == ' ' || s[-1] == ',') && (!s[n] || s[n] == ' ' || s[n] == ',')) return 1;
    return 0;
}

// ---- the lists ----
static struct pkg g_view[MAXPKG]; static int g_nview;   // page 1: the newest version of each app, newest first
static int g_page, g_off[4], g_rowpkg[ROWS], g_filled;
static int g_iv[MAXINST], g_niv;   // page 2's rows: g_inst indexes (bundled payloads left out)
static const struct pkg *best(const char *slug);
static const char *deps_for(const char *slug, const char *deps);
static int napps_of(const struct pkg *all, int n, int src) {   // the apps a list shows (a payload / phoned another package bundles: not one)
    int c = 0;
    for (int i = 0; i < n; i++) {
        if (src >= 0 && all[i].src != src) continue;
        int dup = 0; for (int k = 0; k < i; k++) if (!strcmp(all[k].slug, all[i].slug) && (src < 0 || all[k].src == src)) dup = 1;
        int b = 0; if (!strcmp(all[i].kind, "payload") || !strcmp(all[i].kind, "host")) for (int k = 0; k < n; k++) if (has_dep(deps_for(all[k].slug, all[k].depends), all[i].slug)) b = 1;
        if (!dup && !b) c++;
    }
    return c;
}
static const char *deps_of(const struct inst *in) { const struct pkg *p; return deps_for(in->slug, in->depends[0] ? in->depends : (p = best(in->slug)) ? p->depends : ""); }
static const struct pkg *newest_any(const char *slug) {   // any version of slug in the lists (payloads aren't in g_view)
    static struct pkg q; int ok = 0; pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_npkg; i++) if (!strcmp(g_pkg[i].slug, slug) && (!ok || vercmp(g_pkg[i].version, q.version) > 0)) { q = g_pkg[i]; ok = 1; }
    pthread_mutex_unlock(&g_mu); return ok ? &q : NULL;
}
// a row's payloads: "+ Payload test31" (or "test31 -> test32" when outdated, or "Payload missing"); *up = one is outdated
static void payload_line(char *d, size_t n, const char *deps, uint32_t *size, int *up) {
    char t[96]; d[0] = 0; copy(t, sizeof t, deps); char *sv = NULL;
    for (char *s = strtok_r(t, ", ", &sv); s; s = strtok_r(NULL, ", ", &sv)) {
        const struct inst *in = installed(s); const struct pkg *p = newest_any(s); size_t o = strlen(d);
        if (p && size) *size += p->size;
        if (in && p && vercmp(p->version, in->version) > 0) { if (up) *up = 1; snprintf(d + o, n - o, "%s+ Payload %s%s â %s%s", o ? " " : "", VP(in->version), VP(p->version)); }
        else if (in || p) snprintf(d + o, n - o, "%s+ Payload %s%s", o ? " " : "", VP(in ? in->version : p->version));
    }
}
static void build_view(void);
static int payload_kill(const char *slug);
static int payload_stop(const char *slug);
// uninstall: the app is told to stop (its <dir>/stop), then its folder goes (app_tick, 1.5 s later)
static char g_rm[24], g_rmname[48], g_rmnext[96]; static double g_rmat; static int g_rmpayload, g_rmlive;   // g_rmlive: a payload left running   // g_rmnext: its payloads, then
static void uninstall(const struct inst *in) {
    char p[160]; snprintf(p, sizeof p, FB_APPS "/%s/stop", in->slug); FILE *f = fopen(p, "w"); if (f) fclose(f);
    g_rmlive = 0; if (in->payload && !payload_stop(in->slug)) g_rmlive = 1;
    copy(g_rm, sizeof g_rm, in->slug); copy(g_rmname, sizeof g_rmname, in->name); g_rmat = phone_now() + 1.5; g_rmpayload = in->payload;
    g_rmnext[0] = 0; char t[96], *sv = NULL; copy(t, sizeof t, deps_of(in));   // its payloads go with it, unless another app needs them
    for (char *s = strtok_r(t, ", ", &sv); s; s = strtok_r(NULL, ", ", &sv)) {
        const struct inst *d = installed(s); int used = 0; if (!d || !d->payload) continue;
        for (int k = 0; k < g_ninst; k++) if (&g_inst[k] != in && has_dep(deps_of(&g_inst[k]), s)) used = 1;
        if (!used) snprintf(g_rmnext + strlen(g_rmnext), sizeof g_rmnext - strlen(g_rmnext), "%s ", s);
    }
    copy(g_subject, sizeof g_subject, in->slug); status("Removing %s\xe2\x80\xa6", in->name); phone_log("uninstall %s", in->slug);
}
static void rm_tick(double t) {
    if (!g_rm[0] || t < g_rmat) return;
    char d[128], p[256]; snprintf(d, sizeof d, FB_APPS "/%s", g_rm);
    DIR *dd = opendir(d); struct dirent *e;
    while (dd && (e = readdir(dd))) if (e->d_name[0] != '.') { snprintf(p, sizeof p, "%s/%s", d, e->d_name); unlink(p); }
    if (dd) closedir(dd);
    int ok = !rmdir(d); phone_log("uninstall %s: %s", g_rm, ok ? "removed" : "folder left");
    if (g_rmnext[0]) {   // the next of its payloads
        char *sp = strchr(g_rmnext, ' '); size_t n = sp ? (size_t)(sp - g_rmnext) : strlen(g_rmnext);
        snprintf(g_rm, sizeof g_rm, "%.*s", (int)n, g_rmnext); memmove(g_rmnext, g_rmnext + n + (sp != NULL), strlen(g_rmnext + n + (sp != NULL)) + 1);
        // (its stop file first, and the same 1.5 s to read it: removed at once, it never saw it and kept running)
        g_rmpayload = 1; if (!payload_stop(g_rm)) g_rmlive = 1; g_rmat = t + 1.5; return;
    }
    if (g_rmpayload && g_rmlive) status("%s removed \xc2\xb7 it runs until the PS5 restarts", g_rmname);
    else status(ok ? "%s removed" : "%s removed (some files were left)", g_rmname);
    g_rm[0] = 0; scan_installed(); build_view(); g_dirty = 1;
}
static const struct pkg *best(const char *slug) {
    const struct pkg *b = NULL;
    for (int i = 0; i < g_nview; i++) if (!strcmp(g_view[i].slug, slug)) b = &g_view[i];
    return b;
}
static int by_date(const void *a, const void *b) {
    const struct pkg *x = a, *y = b; int c = strcmp(y->date, x->date); return c ? c : strcasecmp(x->name, y->name);
}
static void build_view(void) {
    pthread_mutex_lock(&g_mu); g_nview = 0;
    for (int i = 0; i < g_npkg; i++) {
        int k = 0; while (k < g_nview && strcmp(g_view[k].slug, g_pkg[i].slug)) k++;
        if (k == g_nview) g_view[g_nview++] = g_pkg[i]; else if (vercmp(g_pkg[i].version, g_view[k].version) > 0) g_view[k] = g_pkg[i];
    }
    pthread_mutex_unlock(&g_mu);
    int m = 0;   // a payload another app depends on is shown in that app's row, not as a row of its own
    for (int i = 0; i < g_nview; i++) {
        int bundled = 0; if (!strcmp(g_view[i].kind, "payload") || !strcmp(g_view[i].kind, "host")) for (int k = 0; k < g_nview; k++) if (has_dep(deps_for(g_view[k].slug, g_view[k].depends), g_view[i].slug)) bundled = 1;
        if (!bundled) g_view[m++] = g_view[i];
    }
    g_nview = m;
    g_niv = 0;   // Installed: the same, with the installed apps' own app.json depends (else their package's)
    for (int i = 0; i < g_ninst; i++) {
        int bundled = 0;
        if (g_inst[i].payload || !strcmp(g_inst[i].slug, "phoned")) for (int k = 0; k < g_ninst; k++) if (k != i && has_dep(deps_of(&g_inst[k]), g_inst[i].slug)) bundled = 1;
        if (!bundled) g_iv[g_niv++] = i;
    }
    qsort(g_view, g_nview, sizeof *g_view, by_date);
    static struct pkg up[MAXPKG]; int nu = 0, k = 0;   // as Cydia's Changes: the updates for installed apps first
    for (int i = 0; i < g_nview; i++) { const struct inst *in = installed(g_view[i].slug); if (in && vercmp(g_view[i].version, in->version) > 0) up[nu++] = g_view[i]; }
    for (int i = 0; i < g_nview; i++) { const struct inst *in = installed(g_view[i].slug); if (!(in && vercmp(g_view[i].version, in->version) > 0)) up[nu + k++] = g_view[i]; }
    memcpy(g_view, up, g_nview * sizeof *g_view);
}
// ---- text widths (phonekit.app.text_w: the game's font, a little generous): long text ends in "..." at its column ----
static double ch_em(const char *s, size_t *adv) {
    unsigned char c = (unsigned char)*s; size_t k = 1;
    if (c < 0x20) { *adv = 1; return 0; }   // (\x01 / \x02: a version's color, set after fit: code())
    if (c >= 0x80) { while (((unsigned char)s[k] & 0xc0) == 0x80) k++; *adv = k; return c == 0xc2 && (unsigned char)s[1] == 0xb7 ? 0.3 : 0.68; }   // a middle dot; arrows, ...
    *adv = 1;
    if (strchr(" .,:;!|il'", c)) return 0.3;
    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("@_mwMW", c)) return 0.68;
    return 0.56;
}
static double text_w(const char *s, int size) { double em = 0; size_t a; for (; *s; s += a) em += ch_em(s, &a); return em * size * 1.08; }
static int g_light;
static void code(char *d, size_t dn) {   // \x01 ... \x02 (kept by fit, no width) -> the text color ... back to the line's
    char t[512]; size_t m = 0; const char *on = g_light ? "~COLOR_PURE_BLACK~" : "~COLOR_PURE_WHITE~";
    for (const char *s = d; *s && m < sizeof t - 24; s++) {
        if (*s == 1) { size_t n = strlen(on); memcpy(t + m, on, n); m += n; } else if (*s == 2) { memcpy(t + m, "~s~", 3); m += 3; } else t[m++] = *s; }
    t[m] = 0; snprintf(d, dn, "%s", t);
}
static void fit(char *d, size_t dn, const char *s, double w, int size) {   // s ("~" dropped: the game's codes) cut to w units
    char t[256]; size_t m = 0, k = 0, a; for (; *s && m < sizeof t - 1; s++) if (*s != '~') t[m++] = *s; t[m] = 0;
    if (!t[0]) { snprintf(d, dn, " "); return; }
    if (text_w(t, size) <= w) { snprintf(d, dn, "%s", t); return; }
    double x = 0, ell = 0.68 * size * 1.08;
    while (t[k]) { double c = ch_em(t + k, &a) * size * 1.08; if (x + c > w - ell) break; x += c; k += a; }
    while (k && t[k - 1] == ' ') k--;
    snprintf(d, dn, "%.*s\xe2\x80\xa6", (int)k, t);
}
static void kb(char *d, size_t n, uint32_t b) {   // "145 KB", "1.2 MB"
    if (!b) { copy(d, n, ""); return; }
    if (b < 1000u * 1024) snprintf(d, n, "%u KB", (b + 1023) / 1024); else snprintf(d, n, "%.1f MB", b / 1048576.0);
}
static int g_resend;   // a page came up: send everything again
static void text_if_changed(int i, const char *t) {   // (the texts go to the game over UDP: only when they change)
    static char last[6][512]; if (!g_resend && !strcmp(last[i], t)) return; copy(last[i], sizeof last[i], t); phone_text(i, t);
}
static int g_nopics;   // (diagnostic: <app dir>/nopics - row icons not sent)
static void picture_if_changed(int slot, int i, const char *path) { if (g_nopics) return;   // an app's icon, else the built-in tile
    static char last[ROWS + 1][128]; static int had[ROWS + 1];
    size_t il = 0; uint8_t *ib = path[0] ? (uint8_t *)fb_slurp(path, ICON_SIZE, &il) : NULL; int ok = ib && il == ICON_SIZE;
    if (g_resend || strcmp(last[i], path) || had[i] != ok) { copy(last[i], sizeof last[i], path); had[i] = ok; phone_picture(slot, ok ? ib : NULL, ICON_SIZE); }
    free(ib);
}
static int g_light;          // light mode (the variant screens): the file <dir>/light; dark is the default
#define INK (g_light ? "~COLOR_PURE_BLACK~" : "~COLOR_PURE_WHITE~")
#define DIM "~COLOR_GRAY_MID~"   // (an opaque gray: in rich text the EMPHASIS colors lose their alpha, so came out white)
static int job_pct(const char *slug) {   // the download's percentage if slug is being installed, else -1
    if (!g_busy || !g_job_install || (slug && strcmp(slug, g_job.slug))) return -1;
    uint32_t t = g_total ? g_total : 1; return g_got >= t ? 100 : (int)((uint64_t)g_got * 100 / t);
}
static const char *start_text(const char *start) {   // when a payload loads (repo Start)
    return !strcmp(start, "game") ? "Starts with the game" : !strcmp(start, "boot") ? "Loads before the game starts" : "Loads at once";
}
static const char *update_text(const char *upd, const char *stop) {   // when a new build replaces a running payload (repo Update / Stop)
    return live_payload(upd) ? "Updates while you play" : !strcmp(upd, "takeover") || !strcmp(upd, "live") || !strcmp(stop, "clean") || !strcmp(stop, "kill") ? "Updates when the game closes" : "Updates the next time it starts";
}
static const char *stop_text(const char *stop) { return !strcmp(stop, "clean") ? "Uninstall stops it" : !strcmp(stop, "kill") ? "Off or uninstall ends it" : "Runs until a restart"; }   // (repo Stop)
// a payload being removed: its stop file (repo Stop: clean), or ended by name (kill). 1: it stops; 0: it runs on
static int payload_stop(const char *slug) {
    char p[160], stop[8] = ""; snprintf(p, sizeof p, FB_APPS "/%s/app.json", slug); char *j = slurp(p, 8192); json_str(j, "stop", stop, sizeof stop); free(j);
    snprintf(p, sizeof p, FB_APPS "/%s/stop", slug); FILE *f = fopen(p, "w"); if (f) fclose(f);
    return !strcmp(stop, "clean") || payload_kill(slug) > 0;
}
// repo Stop: kill - a payload that never reads its stop file: ended by its process name (app.json "running": name ...)
static int payload_kill(const char *slug) {
    char p[160], stop[8] = "", run[128] = ""; snprintf(p, sizeof p, FB_APPS "/%s/app.json", slug); char *j = slurp(p, 8192);
    json_str(j, "stop", stop, sizeof stop); json_str(j, "running", run, sizeof run); free(j);
    if (strcmp(stop, "kill")) return 0;
    int n = fb_kill(run); phone_log("payload %s: ended %d process%s (%s)", slug, n, n == 1 ? "" : "es", run); return n;
}
static int dep_off(const char *slug);
static int dep_outdated(const char *deps) { char l[96]; int up = 0; payload_line(l, sizeof l, deps, NULL, &up); return up; }

// ---- pages 1-3: ROWS rows, four lines each: the left column (the name, then in gray the description and the version),
// the right one (the action or the download's progress, the size; the range under the rows). Rows 0-2: TEXT(0) / TEXT(1),
// 3-5: TEXT(4) / TEXT(5) (a text is 511 bytes). INT(2) bits 2-4: the rows filled (their icons show).
static void render_list(void) {
    char A2[2][512], C2[2][512], l1[96], l2[160], l3[160], r1[48], r2[32], t1[128], t2[160], t3[320]; size_t O2[2] = {0}, W2[2] = {0}; int total, i, filled = 0;
    A2[0][0] = A2[1][0] = C2[0][0] = C2[1][0] = 0;
    static char icon[ROWS][128];
    pthread_mutex_lock(&g_mu); int nsrc = g_nsrc; struct src srcs[MAXSRC]; memcpy(srcs, g_src, sizeof srcs);
    int napps[MAXSRC] = {0}; pthread_mutex_lock(&g_mu); for (i = 0; i < MAXSRC && i < g_nsrc; i++) napps[i] = napps_of(g_pkg, g_npkg, i); pthread_mutex_unlock(&g_mu);
    pthread_mutex_unlock(&g_mu);
    total = g_page == 1 ? g_nview : g_page == 2 ? g_niv : nsrc;
    if (g_off[g_page] >= total) g_off[g_page] = total ? (total - 1) / ROWS * ROWS : 0;
    for (i = 0; i < ROWS; i++) {
        int k = g_off[g_page] + i, blue = 0, green = 0; g_rowpkg[i] = -1; l1[0] = l2[0] = l3[0] = r1[0] = r2[0] = 0; icon[i][0] = 0;
        if (k < total && g_page == 3) {   // a source: its name, its URL; what it gave
            const struct src *r = &srcs[k]; g_rowpkg[i] = k;
            copy(l1, sizeof l1, r->name); copy(l2, sizeof l2, r->shown);
            if (r->err) copy(r1, sizeof r1, "Offline"); else snprintf(r1, sizeof r1, "%d app%s", napps[k], napps[k] == 1 ? "" : "s");
        } else if (k < total) {
            const struct pkg *p; const struct inst *in;
            if (g_page == 1) { p = &g_view[k]; in = installed(p->slug); } else { in = &g_inst[g_iv[k]]; p = best(in->slug); }
            g_rowpkg[i] = k; const char *slug = p ? p->slug : in->slug, *deps = in ? deps_of(in) : deps_for(p->slug, p->depends);
            int newer = in && p && vercmp(p->version, in->version) > 0, up = in && (newer || dep_outdated(deps)), pct = job_pct(slug);
            copy(l1, sizeof l1, in ? in->name : p->name);
            copy(l2, sizeof l2, p ? (p->desc[0] ? p->desc : p->changes) : "Not in your sources");
            // versions as \x01 ... \x02 (white on the gray line, as code: code() after fit); its payload's too
            if (newer) snprintf(l3, sizeof l3, "\x01%s%s\x02 \xe2\x86\x92 \x01%s%s\x02", VP(in->version), VP(p->version)); else snprintf(l3, sizeof l3, "\x01%s%s\x02", VP(in ? in->version : p->version));
            if (deps[0]) {
                char d[96], *sv = NULL; copy(d, sizeof d, deps); const char *s1 = strtok_r(d, ", ", &sv);
                const struct inst *di = s1 ? installed(s1) : NULL; const struct pkg *dp = s1 ? newest_any(s1) : NULL; size_t o3 = strlen(l3);
                if (di && dp && vercmp(dp->version, di->version) > 0) snprintf(l3 + o3, sizeof l3 - o3, " \xc2\xb7 + payload \x01%s%s\x02 \xe2\x86\x92 \x01%s%s\x02", VP(di->version), VP(dp->version));
                else if (di || dp) snprintf(l3 + o3, sizeof l3 - o3, " \xc2\xb7 + payload \x01%s%s\x02", VP(di ? di->version : dp->version));
                else snprintf(l3 + o3, sizeof l3 - o3, " \xc2\xb7 + payload");
            }
            if (pct >= 0) { snprintf(r1, sizeof r1, pct < 100 ? "%d%%" : "Installing", pct); blue = 1; }
            else if (g_rm[0] && !strcmp(g_rm, slug)) copy(r1, sizeof r1, "Removing");
            else if (!strcmp(g_fail, slug) && !g_busy) copy(r1, sizeof r1, "Failed");
            else if (in && stale(slug)) { copy(r1, sizeof r1, "Restart"); blue = 1; }   // updated: the game shows it after a restart
            else if (up) { copy(r1, sizeof r1, "Update"); green = 1; }
            else if (!in) { copy(r1, sizeof r1, "Get"); blue = 1; }
            else if (g_page == 1) copy(r1, sizeof r1, "Installed");
            uint32_t sz = p ? p->size : in->size;
            if (g_page == 1 && p) payload_line(t3, sizeof t3, deps_for(p->slug, p->depends), &sz, NULL);
            else for (int x = 0; x < g_ninst; x++) if (&g_inst[x] != in && has_dep(deps, g_inst[x].slug)) sz += g_inst[x].size;
            if (!strcmp(p ? p->kind : "", "payload") || (in && in->payload)) copy(r2, sizeof r2, "Payload"); else if (!sz) r2[0] = 0; else kb(r2, sizeof r2, sz);
            if (g_page == 2) { snprintf(icon[i], sizeof icon[i], FB_APPS "/%s/icon.bc7", in->slug); struct stat ist; if (stat(icon[i], &ist) && p) icon[i][0] = 0; }
            if (!icon[i][0] && p) icon_cached(p, icon[i], sizeof icon[i]);
        } else if (!i && !total) copy(l1, sizeof l1, g_page == 1 ? (g_busy ? "Looking for apps\xe2\x80\xa6" : "No apps yet") : g_page == 2 ? "No apps installed yet" : "No sources");
        if (g_rowpkg[i] >= 0) filled = i + 1;
        // each line as wide as its column leaves: the right column's text (and a gap) on the first two
        fit(t1, sizeof t1, l1, COL_W - (r1[0] ? text_w(r1, LIST_PT) + 28 : 0), LIST_PT);
        fit(t2, sizeof t2, l2, COL_W - (r2[0] ? text_w(r2, LIST_PT) + 28 : 0), LIST_PT);
        fit(t3, sizeof t3, l3, COL_W, LIST_PT);
        char t3p[160]; { size_t m = 0; for (const char *c = t3; *c && m < sizeof t3p - 1; c++) if (*c > 2) t3p[m++] = *c; t3p[m] = 0; }   // (plain: a full text slot)
        code(t3, sizeof t3);
        int h = i >= ROWS / 2; char *a = A2[h], *c = C2[h]; size_t o = O2[h], w = W2[h];   // (this row's half)
        int n = snprintf(a + o, sizeof A2[h] - o, "%s%s~s~~n~%s~n~%s~n~ ~n~", INK, t1, t2, t3);
        if (n < 0 || o + n >= sizeof A2[h]) n = snprintf(a + o, sizeof A2[h] - o, "%s%s~s~~n~%s~n~%s~n~ ~n~", INK, t1, t2, t3p);   // (the versions' colors left out)
        if (n < 0 || o + n >= sizeof A2[h]) { n = snprintf(a + o, sizeof A2[h] - o, "%s%s~s~~n~ ~n~ ~n~ ~n~", INK, t1); if (n < 0 || o + n >= sizeof A2[h]) break; }
        O2[h] = o + n;
        const char *col = blue ? "~COLOR_PHONE_OS_BLUE~" : green ? "~COLOR_VALUE_POSITIVE~" : (g_page == 3 && r1[0] == 'O') || !strcmp(r1, "Failed") ? "~COLOR_VALUE_NEGATIVE~" : "";
        n = snprintf(c + w, sizeof C2[h] - w, "%s%s~s~~n~%s~n~ ~n~ ~n~", col, r1[0] ? r1 : " ", r2[0] ? r2 : " ");
        if (n < 0 || w + n >= sizeof C2[h] - 64) break;
        W2[h] = w + n;
    }
    if (total) {   // the range, always (under the last row: the second half's right column)
        int x = g_off[g_page] + 1, y = g_off[g_page] + ROWS; if (y > total) y = total;
        snprintf(C2[1] + W2[1], sizeof C2[1] - W2[1], "%d\xe2\x80\x93%d of %d", x, y, total);
    }
    text_if_changed(0, A2[0]); text_if_changed(1, C2[0]); text_if_changed(4, A2[1][0] ? A2[1] : " "); text_if_changed(5, C2[1][0] ? C2[1] : " ");
    g_filled = filled;
    static const int slot[ROWS] = {PIC_ROW0, PIC_ROW1, PIC_ROW2, PIC_ROW3, PIC_ROW4, PIC_ROW5};
    for (i = 0; i < ROWS; i++) picture_if_changed(slot[i], i, icon[i]);
}

// ---- pages 4-5: the app a row of Apps / Installed opened (its focus told us which: g_sel) ----
static char g_sel[24]; static int g_confirm, g_focusrow;
static const struct pkg *sel_pkg(void) { const struct pkg *p = best(g_sel); return p ? p : newest_any(g_sel); }
static int detail_bits(void) {   // INT(2) bits 2-3 the main button, 4 removable, 6 confirm the uninstall
    const struct pkg *p = sel_pkg(); const struct inst *in = installed(g_sel);
    int main = !p ? 0 : !in ? 1 : (vercmp(p->version, in->version) > 0 || dep_outdated(deps_of(in))) ? 2 : 3;
    int rem = in && strcmp(g_sel, APP_SLUG) && strcmp(g_sel, "phoned") && !g_rm[0];
    return main << 2 | rem << 4 | (rem && g_confirm) << 6;
}
__attribute__((unused)) static int body_lines(const char *b) {   // the lines b takes wrapped at BODY_W (words, as the game wraps; codes left out)
    int lines = 1; double x = 0, sp = 0.3 * BODY_PT * 1.08;
    while (*b) {
        if (!strncmp(b, "~n~", 3)) { lines++; x = 0; b += 3; continue; }
        if (*b == '~') { const char *e = strchr(b + 1, '~'); b = e ? e + 1 : b + 1; continue; }
        if (*b == ' ') { b++; continue; }
        char w[96]; size_t k = 0; while (*b && *b != ' ' && *b != '~' && k < sizeof w - 1) w[k++] = *b++; w[k] = 0;
        double ww = text_w(w, BODY_PT);
        if (x > 0 && x + sp + ww > BODY_W) { lines++; x = ww; } else x += (x > 0 ? sp : 0) + ww;
    }
    return lines;
}
static void render_details(void) {
    const struct pkg *p = sel_pkg(); const struct inst *in = installed(g_sel); char name[96], b[512], t[160], sz[32]; size_t o = 0;
    if (!p && !in) { text_if_changed(0, " "); text_if_changed(4, " "); text_if_changed(2, " "); text_if_changed(1, " "); return; }
    fit(name, sizeof name, in ? in->name : p->name, 2 * NAME_W - NAME_PT * 3, NAME_PT); text_if_changed(0, name);   // (two lines: the label wraps)
    #define ADD(...) do { int n_ = snprintf(b + o, sizeof b - o, __VA_ARGS__); if (n_ > 0 && o + n_ < sizeof b) o += n_; else b[o] = 0; } while (0)
    // under the name (TEXT(2)): versions, size, source; while it installs or is removed (and a while after), what's going on
    uint32_t size = p ? p->size : in->size; const char *deps = in ? deps_of(in) : deps_for(p->slug, p->depends);
    if (p) payload_line(t, sizeof t, deps, &size, NULL);
    kb(sz, sizeof sz, size);
    char src[48] = "", meta[200], line[200]; if (p) { pthread_mutex_lock(&g_mu); if (p->src < g_nsrc) copy(src, sizeof src, g_src[p->src].name); pthread_mutex_unlock(&g_mu); }
    if (in && p && vercmp(p->version, in->version) > 0) snprintf(t, sizeof t, "%s%s \xe2\x86\x92 %s%s", VP(in->version), VP(p->version));
    else snprintf(t, sizeof t, "%s%s%s", in ? "Installed \xc2\xb7 " : "Version ", VP(in ? in->version : p->version));
    if (!size) sz[0] = 0;
    // under the name: installed or not, the version, size, source
    snprintf(meta, sizeof meta, "%s%s%s%s%s", t, sz[0] ? " \xc2\xb7 " : "", sz, src[0] || !p ? " \xc2\xb7 " : "", src[0] ? src : !p ? "Not in your sources" : "");
    char st[200]; double st_t; pthread_mutex_lock(&g_mu); copy(st, sizeof st, g_status); st_t = g_status_t; pthread_mutex_unlock(&g_mu);
    int mine = !strcmp(g_subject, g_sel), pct = mine ? job_pct(NULL) : -1, live = mine && ((g_busy && g_job_install) || (g_rm[0] && !strcmp(g_rm, g_sel)));
    if (mine && (live || phone_now() - st_t < 10)) {
        int bad = !strncmp(st, "Download failed", 15) || !strncmp(st, "Couldn't", 8) || strstr(st, "isn't in your sources");
        if (pct >= 0 && pct < 100 && !strncmp(st, "Downloading", 11)) snprintf(line, sizeof line, "%s \xc2\xb7 %d%%", st, pct); else copy(line, sizeof line, st);
        fit(t, sizeof t, line, 2 * NAME_W - META_PT * 3, META_PT); snprintf(meta, sizeof meta, "%s%s", bad ? "~COLOR_VALUE_NEGATIVE~" : "~COLOR_PHONE_OS_BLUE~", t);
    } else if (in && stale(in->slug)) {   // updated, the game still shows the old one (host.c stale_write)
        const char *why = !strcmp(in->slug, "phoned") ? "Updated \xc2\xb7 close the game to finish" : "Updated \xc2\xb7 restart the game to see it";
        snprintf(line, sizeof line, "%s \xc2\xb7 %s", t, why); fit(t, sizeof t, line, 2 * NAME_W - META_PT * 3, META_PT); snprintf(meta, sizeof meta, "~COLOR_PHONE_OS_BLUE~%s", t);
    } else { fit(t, sizeof t, meta, 2 * NAME_W - META_PT * 3, META_PT); copy(meta, sizeof meta, t); }
    text_if_changed(2, meta);
    // the depiction: DESCRIPTION, WHAT'S NEW (gray headings), a blank line before each
    ADD("%sDESCRIPTION~s~~n~%s", DIM, p && p->desc[0] ? p->desc : "No description");
    if ((p && !strcmp(p->kind, "payload")) || (in && in->payload)) ADD("~n~Payload \xc2\xb7 %s \xc2\xb7 %s \xc2\xb7 %s", start_text(p ? p->start : ""), update_text(p ? p->update : "", p ? p->stop : ""), stop_text(p ? p->stop : ""));
    else if (host_apps() && !(p && !strcmp(p->kind, "host")) && strcmp(g_sel, APP_SLUG)) ADD("~n~Loads at once \xc2\xb7 Updates while you play");
    if (p && p->changes[0]) ADD("~n~~n~%sWHAT'S NEW IN %s~s~~n~%s", DIM, p->version, p->changes);
    #undef ADD
    text_if_changed(4, b);   // (its own text: the lists' columns never reach this wrapped label)
    // INCLUDES (its first payload): name and version (TEXT(1)), the switch (INT(0): inc_state), then dim its path, when it
    // loads, how it stops (TEXT(5); blue Not installed / Update available instead of the last)
    char inc[128] = "", sub[384] = "";
    if (deps[0]) {
        char d[96], *sv = NULL; copy(d, sizeof d, deps); char *s = strtok_r(d, ", ", &sv);
        if (s) {
            const struct inst *di = installed(s); const struct pkg *dp = newest_any(s);
            int up = di && dp && vercmp(dp->version, di->version) > 0;
            snprintf(inc, sizeof inc, "%s %s%s", dp ? dp->name : di ? di->name : s, VP(di ? di->version : dp ? dp->version : ""));
            char path[160], fp[160]; struct stat es; snprintf(path, sizeof path, FB_APPS "/%s/app.elf", s);
            int host = !strcmp(s, "phoned");
            if (host && stat(path, &es)) copy(path, sizeof path, "FruitBasket.elf (sent to the ELF loader)");   // (not installed from a repo yet)
            fit(fp, sizeof fp, path, INC_SUB_W, INC_SUB_PT);
            const char *run = di && dp && dp->running[0] ? dp->running : di ? di->running : "";
            int on = di && !host && !dep_off(s) && fb_running(run);
            char l2[96];
            if (host) copy(l2, sizeof l2, "~COLOR_VALUE_POSITIVE~Running~s~ \xc2\xb7 runs your apps");   // (this app is talking to it)
            else if (on) snprintf(l2, sizeof l2, "~COLOR_VALUE_POSITIVE~Running~s~%s", dp && !strcmp(dp->start, "game") ? " \xc2\xb7 starts with the game" : "");
            else copy(l2, sizeof l2, start_text(dp ? dp->start : ""));
            char upd[64]; snprintf(upd, sizeof upd, "~COLOR_PHONE_OS_BLUE~Update to %s%s~s~", VP(dp ? dp->version : ""));   // (the Update button above installs it)
            const char *l3 = up ? upd : !di ? "~COLOR_PHONE_OS_BLUE~Not installed \xc2\xb7 Cross installs it~s~"
                           : host ? (stale(s) ? "~COLOR_PHONE_OS_BLUE~Updated \xc2\xb7 close the game to finish~s~" : host_hot() ? "Updates while you play" : "Updates when the game is closed") : update_text(dp ? dp->update : "", dp ? dp->stop : "");
            snprintf(sub, sizeof sub, "%s~n~%s~n~%s", fp, l2, l3);
        }
    }
    text_if_changed(1, inc[0] ? inc : DIM "None~s~"); text_if_changed(5, sub[0] ? sub : " ");
    char ip[128] = ""; struct stat ist;
    if (in) { snprintf(ip, sizeof ip, FB_APPS "/%s/icon.bc7", in->slug); if (stat(ip, &ist)) ip[0] = 0; }
    if (!ip[0] && p) icon_cached(p, ip, sizeof ip);
    picture_if_changed(PIC_DETAIL, ROWS, ip);
}
static void render(void) {
    struct stat st_; if (!stat(FB_APPS "/fruitbasket/norender", &st_)) return;   // (diagnostic: no texts / pictures sent)
    if (!stat(FB_APPS "/fruitbasket/nopics", &st_)) g_nopics = 1; else g_nopics = 0;
    if (g_page >= 1 && g_page <= 3) render_list(); else if (g_page == 4 || g_page == 5) render_details();
}
static void row_focus(int i) {   // a row got focus: Cross on it opens its app's details (Sources: says what it is)
    g_focusrow = i; int k = g_rowpkg[i];
    if (g_page == 1 || g_page == 2) copy(g_sel, sizeof g_sel, k < 0 ? "" : g_page == 1 ? g_view[k].slug : g_inst[g_iv[k]].slug);
}
static void open_source(void) {
    int k = g_rowpkg[g_focusrow]; char nm[48] = ""; if (k < 0) return;
    pthread_mutex_lock(&g_mu); if (k < g_nsrc) copy(nm, sizeof nm, g_src[k].name); pthread_mutex_unlock(&g_mu);
    if (nm[0]) phone_log("source %s (row %d)", nm, k);   // (nothing to do on a source yet)
}
static void main_button(void) {   // Install / Update / Reinstall
    const struct pkg *p = sel_pkg(); g_confirm = 0;
    if (!p) { status("%s isn't in your sources", g_sel[0] ? g_sel : "This app"); return; }
    struct pkg q = *p; copy(g_subject, sizeof g_subject, g_sel); start_job(&q); g_dirty = 1;
}
static int dep_off(const char *slug) { char p[160]; struct stat st; snprintf(p, sizeof p, FB_APPS "/%s/disabled", slug); return !stat(p, &st); }
static void payload_toggle(void) {   // INCLUDES row: Cross turns its payload off / on (phoned skips a disabled one), or installs it
    const struct pkg *p = sel_pkg(); const struct inst *in = installed(g_sel);
    char d[96], *sv = NULL; copy(d, sizeof d, in ? deps_of(in) : p ? deps_for(p->slug, p->depends) : ""); char *s = strtok_r(d, ", ", &sv); if (!s) return;
    const struct inst *di = installed(s); const struct pkg *dp = newest_any(s); g_confirm = 0;
    if (!strcmp(s, "phoned")) {   // FruitBasket system: never off; Cross installs its update
        if (di && dp && vercmp(dp->version, di->version) > 0) { struct pkg q = *dp; copy(g_subject, sizeof g_subject, g_sel); start_job(&q); g_dirty = 1; }
        else status("FruitBasket system runs FruitBasket: it can't be turned off");
        return;
    }
    if (!di || (dp && vercmp(dp->version, di->version) > 0)) {   // not installed, or an update (the row says "Cross installs it")
        if (!dp) { status("%s isn't in your sources", s); return; } struct pkg q = *dp; copy(g_subject, sizeof g_subject, g_sel); start_job(&q); g_dirty = 1; return; }
    char dis[160], stp[160]; snprintf(dis, sizeof dis, FB_APPS "/%s/disabled", s); snprintf(stp, sizeof stp, FB_APPS "/%s/stop", s);
    if (dep_off(s)) { unlink(dis); unlink(stp); { char sp[160]; snprintf(sp, sizeof sp, FB_APPS "/%s/start", s); FILE *f = fopen(sp, "w"); if (f) fclose(f); }   // (phoned: send it again)
                      status(dp && !strcmp(dp->start, "boot") ? "%s on from the next boot" : "%s on", di->name); }
    else {   // off: phoned won't start it again; its stop file stops it now if it can (repo Stop: clean)
        FILE *f = fopen(dis, "w"); if (f) fclose(f); f = fopen(stp, "w"); if (f) fclose(f);
        int ended = payload_kill(s);
        status(ended || (dp && !strcmp(dp->stop, "clean")) ? "%s off" : "%s off from the next restart", di->name); }
    phone_log("payload %s %s", s, dep_off(s) ? "off" : "on"); g_dirty = 1;
}
static void remove_button(void) {   // Uninstall: the first press asks (the button says "Press again to uninstall")
    const struct inst *in = installed(g_sel);
    copy(g_subject, sizeof g_subject, g_sel);
    if (!in) { g_confirm = 0; status("Not installed"); return; }
    if (!strcmp(in->slug, APP_SLUG)) { status("FruitBasket can't remove itself"); return; }
    if (g_rm[0]) { status("Wait for %s to be removed", g_rmname); return; }
    if (!g_confirm) { g_confirm = 1; return; }
    g_confirm = 0; uninstall(in); g_dirty = 1;
}

static int n_updates(void) {   // installed apps with a newer version (or payload) in the lists: the Installed tab's badge
    int n = 0; char l3[96];
    for (int i = 0; i < g_niv; i++) { const struct inst *in = &g_inst[g_iv[i]]; const struct pkg *p = best(in->slug); int dup = 0;
        payload_line(l3, sizeof l3, deps_of(in), NULL, &dup); if ((p && vercmp(p->version, in->version) > 0) || dup) n++; }
    return n;
}
static void update_all(void) {   // Installed's Update All: every app n_updates counts, one after another (FruitBasket last)
    if (g_busy) { status(g_job_install ? "Wait for %s to finish" : "Wait for the check to finish", g_job.name); return; }
    char l3[96]; int self = -1; g_nall = 0;
    for (int i = 0; i < g_niv && g_nall < (int)(sizeof g_all / sizeof *g_all); i++) {
        const struct inst *in = &g_inst[g_iv[i]]; const struct pkg *p = best(in->slug); int dup = 0;
        payload_line(l3, sizeof l3, deps_of(in), NULL, &dup);
        if (!p || !((vercmp(p->version, in->version) > 0) || dup)) continue;
        if (!strcmp(in->slug, APP_SLUG)) { self = i; continue; }
        g_all[g_nall++] = *p; }
    if (self >= 0 && g_nall < (int)(sizeof g_all / sizeof *g_all)) g_all[g_nall++] = *best(g_inst[g_iv[self]].slug);
    if (!g_nall) { status("Everything is up to date"); return; }
    g_fail[0] = 0; g_job_install = 2; g_job = g_all[0]; g_busy = 1; pthread_t t;
    if (pthread_create(&t, NULL, worker, NULL)) { g_busy = 0; status("Couldn't start"); return; }
    pthread_detach(t); status(g_nall == 1 ? "Updating 1 app\xe2\x80\xa6" : "Updating %d apps\xe2\x80\xa6", g_nall); g_dirty = 1;
}
static void light_path(char *p, size_t n) { snprintf(p, n, "%s/light", phone_dir()); }
void app_init(void) {
    { char p[160]; struct stat st; light_path(p, sizeof p); g_light = !stat(p, &st); phone_variant(g_light); }
    pthread_mutex_lock(&g_mu); load_sources(); pthread_mutex_unlock(&g_mu);
    for (int i = 0; i < g_nsrc; i++) release_name(&g_src[i]);
    for (int i = 0; i < g_nsrc; i++) {     // the saved lists right away; the fresh ones after the first refresh
        char cp[96]; snprintf(cp, sizeof cp, CACHE "/%08x.Packages", fnv(g_src[i].url));
        char *t = slurp(cp, LIST_MAX); if (t) { g_npkg += parse_packages(t, i, g_pkg + g_npkg, MAXPKG - g_npkg); free(t); }
    }
    sources_changed(); scan_installed(); build_view(); status("Checking for apps\xe2\x80\xa6");
}
static double g_tstart = -1, g_tcheck = -1e9, g_tscan; 
static void check_soon(void) {     // the Apps / Installed tab opened: check again if the list is empty, failed, stale or its sources changed
    double t = phone_now(); int changed = sources_changed();
    if (!g_busy && (changed || !g_nview || g_failed || t - g_tcheck > 600)) { g_tcheck = t; start_job(NULL); }
}
static int list_page(void) { return g_page >= 1 && g_page <= 3; }   // INT(1) 0: the rows page the list (Left / Right)
#define INC_ON  2000000   // INT(0) on the details pages: the INCLUDES switch (layout.py INC_ON / INC_OFF)
#define INC_OFF 2000001
static int inc_state(void) {   // the selected app's first payload: on / off, or 0 (none, not installed: no switch)
    const struct pkg *p = sel_pkg(); const struct inst *in = installed(g_sel);
    char d[96], *sv = NULL; copy(d, sizeof d, in ? deps_of(in) : p ? deps_for(p->slug, p->depends) : ""); char *s = strtok_r(d, ", ", &sv);
    if (!s || !installed(s) || !strcmp(s, "phoned")) return 0;   // (FruitBasket system: no switch)
    return dep_off(s) ? INC_OFF : INC_ON;
}
static int int2(void) {   // INT(2): bit 0 (lists) checking / (details) its download, 1 dark mode (the switch), 2-4 rows filled (details: 2-6, detail_bits), 5 updates
    int page = g_page >= 1 && g_page <= 3 ? g_filled << 2 : g_page >= 4 ? detail_bits() : 0;
    int busy = g_page >= 4 ? job_pct(NULL) >= 0 && !strcmp(g_subject, g_sel) : g_busy && !g_job_install;   // details: its download; lists: checking
    return busy | (!g_light) << 1 | page | (n_updates() > 0) << 5;
}
void app_tick(double t) {
    if (g_tstart < 0) g_tstart = t;
    if (!g_busy && t - g_tstart > 5 && t - g_tcheck > 6 * 3600) { g_tcheck = t; start_job(NULL); }   // at start, then every 6 h
    rm_tick(t);
    if (t - g_tscan > 5) { g_tscan = t; scan_installed(); g_dirty = 1; }                             // (installs from elsewhere)
    static int pct = -2; int p = job_pct(NULL); if (p != pct) { pct = p; g_dirty = 1; }             // the progress in the row and the bar
    if (g_dirty) { g_dirty = 0; scan_installed(); build_view(); render(); }
    phone_int(2, int2()); phone_int(0, g_page >= 4 && !(int2() & 1) ? inc_state() : (int32_t)(g_got / 1024));   // (details, no download: the switch) phone_int(1, list_page() ? 0 : (int32_t)(g_total / 1024) + 1);
}
void app_event(int ev) {
    if (ev >= PHONE_EV_PAGE(0) && ev < PHONE_EV_PAGE(6)) {
        g_page = ev - PHONE_EV_PAGE(0); g_confirm = 0; phone_log("page %d%s%s", g_page, g_page >= 4 ? ": " : "", g_page >= 4 ? g_sel : "");
        if (g_page >= 1 && g_page <= 3) check_soon();
        g_resend = 1; render(); g_resend = 0; phone_int(2, int2()); phone_int(1, list_page() ? 0 : (int32_t)(g_total / 1024) + 1); return;
    }
    if ((ev & 0x7f) == EV_FB_PAGE) {   // Left / Right on a row: the previous / next ROWS
        int total = g_page == 1 ? g_nview : g_page == 2 ? g_niv : g_nsrc;
        if (g_page < 1 || g_page > 3) return;
        if (PHONE_EV_IS_LEFT(ev)) g_off[g_page] = g_off[g_page] >= ROWS ? g_off[g_page] - ROWS : 0;
        else if (g_off[g_page] + ROWS < total) g_off[g_page] += ROWS;
        render(); row_focus(g_focusrow); return;
    }
    static const int rows[ROWS] = {EV_FB_ROW0, EV_FB_ROW1, EV_FB_ROW2, EV_FB_ROW3, EV_FB_ROW4, EV_FB_ROW5};
    for (int i = 0; i < ROWS; i++) if (ev == rows[i]) { row_focus(i); return; }
    switch (ev) {
    case EV_FB_OPEN: open_source(); break;
    case EV_FB_MAIN: main_button(); break;
    case EV_FB_REMOVE: remove_button(); phone_int(2, int2()); break;
    case EV_FB_INC: payload_toggle(); break;
    case EV_FB_DARK: {
        char p[160]; light_path(p, sizeof p); g_light = !g_light;
        if (g_light) { FILE *f = fopen(p, "w"); if (f) fclose(f); } else unlink(p);
        phone_variant(g_light); g_dirty = 1; phone_int(2, int2()); phone_log("%s mode", g_light ? "light" : "dark"); break; }
    case EV_FB_UPDATE_ALL: update_all(); break;
    case EV_FB_REFRESH: if (!start_job(NULL)) status("Checking for apps\xe2\x80\xa6"); break;
    }
}
