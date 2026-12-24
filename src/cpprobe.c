/*
 * cpprobe - probe and memory-only fix for the wireless CarPlay "200 ms frame-read timeout"
 * on Gen5W (S5W_M) head units. It never writes to /system. Only `fix` writes, and only
 * into the memory of a running process that maps libCarPlayCore.so, after checking the bytes.
 *
 *   cpprobe scan    [lib]            look for the timeout in libCarPlayCore.so (file)
 *   cpprobe mem     [lib]            the same bytes in every running process that maps it
 *   cpprobe monitor <logdir>         service: Wi-Fi receive stalls + CarPlay logcat lines
 *   cpprobe mark    <logdir> [note]  write a user mark into the event log
 *   cpprobe summary <logdir> [lib]   short Korean summary (shown as a toast)
 *   cpprobe fix     <logdir> [lib]   service: 200 ms -> 10 s in running processes (memory only)
 *   cpprobe fixstatus [lib]          short Korean status of the fix
 *   cpprobe stamp                    YYYYMMDD-HHMMSS (local time)
 *
 * Byte patterns: stock  movs r7,#0 / add.w r4,r6,#0x38 / movt r7,#0xffff  (-0x10000 = 200 ms)
 *                patched movs r7,#10 / add.w r4,r6,#0x38 / movt r7,#0     (10 s)
 * as published in Open-HMG/hmgapi-wireless-cp-aa #25/#26 and xwtk/projection.carplay-aa.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define VERSION "1.2.0"
#define DEFAULT_LIB "/system/lib/libCarPlayCore.so"

static const uint8_t WAIT_STOCK[10] = {0x00, 0x27, 0x06, 0xf1, 0x38, 0x04, 0xcf, 0xf6, 0xff, 0x77};
static const uint8_t WAIT_PATCH[10] = {0x0a, 0x27, 0x06, 0xf1, 0x38, 0x04, 0xc0, 0xf2, 0x00, 0x07};

/* ------------------------------------------------------------------ utils */

static uint16_t r16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t r32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

static int64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int64_t wall_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static void fmt_time(int64_t ms, char *out, size_t n)
{
    time_t s = (time_t)(ms / 1000);
    struct tm tm;
    localtime_r(&s, &tm);
    snprintf(out, n, "%04d-%02d-%02d %02d:%02d:%02d.%03d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec, (int)(ms % 1000));
}

/* run a command, capture the first line of stdout (no /bin/sh on Android, so exec directly) */
static int capture(const char *path, char *const argv[], char *out, size_t n)
{
    int p[2];
    pid_t pid;
    ssize_t k, tot = 0;
    out[0] = 0;
    if (pipe(p) != 0)
        return -1;
    pid = fork();
    if (pid < 0) {
        close(p[0]);
        close(p[1]);
        return -1;
    }
    if (pid == 0) {
        dup2(p[1], 1);
        close(p[0]);
        close(p[1]);
        execv(path, argv);
        _exit(127);
    }
    close(p[1]);
    while (tot < (ssize_t)n - 1 && (k = read(p[0], out + tot, n - 1 - tot)) > 0)
        tot += k;
    close(p[0]);
    waitpid(pid, NULL, 0);
    out[tot] = 0;
    for (k = 0; k < tot; k++)
        if (out[k] == '\n' || out[k] == '\r') {
            out[k] = 0;
            break;
        }
    return 0;
}

static const char *g_tzlabel = "UTC";

static void tz_init(void)
{
    static const struct { const char *zone, *posix, *label; } map[] = {
        {"Asia/Seoul", "KST-9", "KST"},  {"Asia/Tokyo", "JST-9", "JST"},
        {"Asia/Shanghai", "CST-8", "CST"}, {"Asia/Taipei", "CST-8", "CST"},
        {"Asia/Singapore", "SGT-8", "SGT"}, {"Europe/London", "GMT0BST,M3.5.0/1,M10.5.0", "UK"},
        {"Europe/Berlin", "CET-1CEST,M3.5.0,M10.5.0/3", "CET"},
        {"America/New_York", "EST5EDT,M3.2.0,M11.1.0", "ET"},
        {"America/Chicago", "CST6CDT,M3.2.0,M11.1.0", "CT"},
        {"America/Denver", "MST7MDT,M3.2.0,M11.1.0", "MT"},
        {"America/Los_Angeles", "PST8PDT,M3.2.0,M11.1.0", "PT"},
        {"America/Toronto", "EST5EDT,M3.2.0,M11.1.0", "ET"},
    };
    char z[96];
    char *argv[] = {"getprop", "persist.sys.timezone", NULL};
    size_t i;
    /* Android keeps its zone in a property; musl can't read Android's tzdata, so map it to a POSIX TZ */
    if (access("/system/bin/getprop", X_OK) == 0 && capture("/system/bin/getprop", argv, z, sizeof z) == 0) {
        for (i = 0; i < sizeof map / sizeof map[0]; i++)
            if (strcmp(z, map[i].zone) == 0) {
                setenv("TZ", map[i].posix, 1);
                g_tzlabel = map[i].label;
                tzset();
                return;
            }
    }
    /* vendor zones such as "Mobis/UTC+09:00": POSIX offsets have the opposite sign */
    {
        char *u = strstr(z, "UTC");
        if (u && (u[3] == '+' || u[3] == '-') && isdigit((unsigned char)u[4])) {
            static char posix[32], label[32];
            int hh = atoi(u + 4), mm = 0;
            char *c = strchr(u + 4, ':');
            if (c)
                mm = atoi(c + 1);
            snprintf(posix, sizeof posix, "UTC%c%02d:%02d", u[3] == '+' ? '-' : '+', hh, mm);
            snprintf(label, sizeof label, "UTC%c%02d:%02d", u[3], hh, mm);
            setenv("TZ", posix, 1);
            g_tzlabel = label;
            tzset();
            return;
        }
    }
    if (getenv("TZ") && *getenv("TZ"))
        g_tzlabel = getenv("TZ");
    tzset();
}

/* ------------------------------------------------------------------ sha256 */

static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(uint32_t h[8], const uint8_t *b)
{
    uint32_t w[64], a, bb, c, d, e, f, g, hh, t1, t2;
    int i;
    for (i = 0; i < 16; i++)
        w[i] = ((uint32_t)b[i * 4] << 24) | ((uint32_t)b[i * 4 + 1] << 16) | ((uint32_t)b[i * 4 + 2] << 8) | b[i * 4 + 3];
    for (i = 16; i < 64; i++)
        w[i] = (ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10)) + w[i - 7] +
               (ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3)) + w[i - 16];
    a = h[0]; bb = h[1]; c = h[2]; d = h[3]; e = h[4]; f = h[5]; g = h[6]; hh = h[7];
    for (i = 0; i < 64; i++) {
        t1 = hh + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & bb) ^ (a & c) ^ (bb & c));
        hh = g; g = f; f = e; e = d + t1; d = c; c = bb; bb = a; a = t1 + t2;
    }
    h[0] += a; h[1] += bb; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

static void sha256_hex(const uint8_t *data, size_t n, char out[65])
{
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    uint8_t tail[128];
    size_t i, rem = n % 64, full = n - rem, tl;
    uint64_t bits = (uint64_t)n * 8;
    for (i = 0; i < full; i += 64)
        sha256_block(h, data + i);
    memset(tail, 0, sizeof tail);
    memcpy(tail, data + full, rem);
    tail[rem] = 0x80;
    tl = (rem < 56) ? 64 : 128;
    for (i = 0; i < 8; i++)
        tail[tl - 1 - i] = (uint8_t)(bits >> (8 * i));
    sha256_block(h, tail);
    if (tl == 128)
        sha256_block(h, tail + 64);
    for (i = 0; i < 8; i++)
        sprintf(out + i * 8, "%08x", h[i]);
}


/* ------------------------------------------------------------------ md5 (HMG-API recipes name libraries by md5) */

static void md5_hex(const uint8_t *data, size_t n, char out[33])
{
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const uint8_t S[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                                  5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
                                  4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                                  6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    uint32_t h[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    uint8_t tail[128];
    size_t rem = n % 64, full = n - rem, tl, off, i;
    uint64_t bits = (uint64_t)n * 8;
    memset(tail, 0, sizeof tail);
    memcpy(tail, data + full, rem);
    tail[rem] = 0x80;
    tl = rem < 56 ? 64 : 128;
    for (i = 0; i < 8; i++)
        tail[tl - 8 + i] = (uint8_t)(bits >> (8 * i));
    for (off = 0; off < full + tl; off += 64) {
        const uint8_t *b = off < full ? data + off : tail + (off - full);
        uint32_t m[16], a = h[0], bb = h[1], c = h[2], d = h[3], f, t;
        int g, j;
        for (j = 0; j < 16; j++)
            m[j] = r32(b + j * 4);
        for (j = 0; j < 64; j++) {
            if (j < 16) { f = (bb & c) | (~bb & d); g = j; }
            else if (j < 32) { f = (d & bb) | (~d & c); g = (5 * j + 1) % 16; }
            else if (j < 48) { f = bb ^ c ^ d; g = (3 * j + 5) % 16; }
            else { f = c ^ (bb | ~d); g = (7 * j) % 16; }
            t = d; d = c; c = bb;
            f = a + f + K[j] + m[g];
            bb = bb + ((f << S[j]) | (f >> (32 - S[j])));
            a = t;
        }
        h[0] += a; h[1] += bb; h[2] += c; h[3] += d;
    }
    for (i = 0; i < 16; i++)
        sprintf(out + i * 2, "%02x", (h[i / 4] >> (8 * (i % 4))) & 0xff);
}

static const char *known_lib(const char *md5)
{
    if (strcmp(md5, "d3a47296437df56fb1ffc7ac3dfca4cb") == 0)
        return "US 260507 stock (HMG-API recipe source)";
    if (strcmp(md5, "c537d5849f1fa881b0c79333ecfd83e4") == 0)
        return "US 260507 with HMG-API Wi-Fi gate patch (file form)";
    if (strcmp(md5, "ef49c09b7ab5eb72298f9973443b66b3") == 0)
        return "KOR V039 (HMG-API/Korea Projection leave it untouched: accepts Wi-Fi natively)";
    return "unknown build";
}

/* ------------------------------------------------------------------ ELF scan */

struct image {
    uint8_t *b;
    size_t n;
};

static int load_file(const char *path, struct image *im)
{
    int fd = open(path, O_RDONLY);
    struct stat st;
    size_t got = 0;
    ssize_t k;
    im->b = NULL;
    im->n = 0;
    if (fd < 0)
        return -1;
    if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 64 * 1024 * 1024) {
        close(fd);
        return -1;
    }
    im->b = malloc((size_t)st.st_size);
    if (!im->b) {
        close(fd);
        return -1;
    }
    while (got < (size_t)st.st_size && (k = read(fd, im->b + got, (size_t)st.st_size - got)) > 0)
        got += (size_t)k;
    close(fd);
    im->n = got;
    return got == (size_t)st.st_size ? 0 : -1;
}

struct sym {
    char name[96];
    uint32_t vaddr, size, foff;
    int found;
};

/* vaddr -> file offset through PT_LOAD */
static int va_to_off(const struct image *im, uint32_t va, uint32_t *off)
{
    uint32_t phoff, i;
    uint16_t phnum, phentsize;
    if (im->n < 52)
        return -1;
    phoff = r32(im->b + 28);
    phentsize = r16(im->b + 42);
    phnum = r16(im->b + 44);
    for (i = 0; i < phnum; i++) {
        const uint8_t *p = im->b + phoff + i * phentsize;
        if ((size_t)(p - im->b) + 32 > im->n)
            return -1;
        if (r32(p) == 1) { /* PT_LOAD */
            uint32_t o = r32(p + 4), v = r32(p + 8), fs = r32(p + 16);
            if (va >= v && va < v + fs) {
                *off = o + (va - v);
                return 0;
            }
        }
    }
    return -1;
}

/* look for a symbol whose name contains `needle` in .dynsym and .symtab */
static void find_sym(const struct image *im, const char *needle, struct sym *out)
{
    uint32_t shoff, i, j;
    uint16_t shnum, shentsize;
    memset(out, 0, sizeof *out);
    if (im->n < 52 || memcmp(im->b, "\x7f" "ELF", 4) != 0 || im->b[4] != 1)
        return;
    shoff = r32(im->b + 32);
    shentsize = r16(im->b + 46);
    shnum = r16(im->b + 48);
    if (shoff == 0 || (size_t)shoff + (size_t)shnum * shentsize > im->n)
        return;
    for (i = 0; i < shnum; i++) {
        const uint8_t *sh = im->b + shoff + i * shentsize;
        uint32_t type = r32(sh + 4), off = r32(sh + 16), size = r32(sh + 20), link = r32(sh + 24);
        const uint8_t *strsh;
        uint32_t stroff, strsize;
        if (type != 2 && type != 11) /* SHT_SYMTAB, SHT_DYNSYM */
            continue;
        if (link >= shnum || (size_t)off + size > im->n)
            continue;
        strsh = im->b + shoff + link * shentsize;
        stroff = r32(strsh + 16);
        strsize = r32(strsh + 20);
        if ((size_t)stroff + strsize > im->n)
            continue;
        for (j = 0; j + 16 <= size; j += 16) {
            const uint8_t *s = im->b + off + j;
            uint32_t nm = r32(s), val = r32(s + 4), sz = r32(s + 8);
            const char *name;
            if (nm >= strsize || val == 0)
                continue;
            name = (const char *)im->b + stroff + nm;
            if (strnlen(name, strsize - nm) == strsize - nm)
                continue;
            if (strstr(name, needle)) {
                snprintf(out->name, sizeof out->name, "%s", name);
                out->vaddr = val & ~1u;
                out->size = sz;
                if (va_to_off(im, out->vaddr, &out->foff) == 0)
                    out->found = 1;
                return;
            }
        }
    }
}

struct cand {
    uint32_t off;
    int rd;
    int in_pf;
};

struct scanres {
    int ok;            /* file read and ELF */
    char sha[65], md5[33];
    size_t size;
    int stock_n, patch_n;
    uint32_t stock_off, patch_off;
    struct sym pf, nsw;
    struct cand c[64];
    int nc, nc_pf;
    int lit_pf;        /* 0xffff0000 literal words inside ProcessFrames */
    const char *verdict;
};

static int is_mov_zero(const uint8_t *p, int rd, int *len)
{
    uint16_t h1 = r16(p), h2 = r16(p + 2);
    if (rd < 8 && h1 == (uint16_t)(0x2000 | (rd << 8))) { /* movs rd,#0 */
        *len = 2;
        return 1;
    }
    if ((h1 == 0xF04F || h1 == 0xF05F) && h2 == (uint16_t)(rd << 8)) { /* mov(s).w rd,#0 */
        *len = 4;
        return 1;
    }
    if (h1 == 0xF240 && h2 == (uint16_t)(rd << 8)) { /* movw rd,#0 */
        *len = 4;
        return 1;
    }
    return 0;
}

static void scan_image(const struct image *im, struct scanres *r)
{
    size_t i;
    memset(r, 0, sizeof *r);
    r->size = im->n;
    sha256_hex(im->b, im->n, r->sha);
    md5_hex(im->b, im->n, r->md5);
    r->ok = (im->n > 52 && memcmp(im->b, "\x7f" "ELF", 4) == 0);
    find_sym(im, "ProcessFrames", &r->pf);
    find_sym(im, "NetSocket_Wait", &r->nsw);
    for (i = 0; i + 10 <= im->n; i += 2) {
        if (memcmp(im->b + i, WAIT_STOCK, 10) == 0) {
            r->stock_n++;
            r->stock_off = (uint32_t)i;
        } else if (memcmp(im->b + i, WAIT_PATCH, 10) == 0) {
            r->patch_n++;
            r->patch_off = (uint32_t)i;
        }
    }
    /* generic: movt rd,#0xffff preceded (within 16 bytes) by a mov rd,#0 */
    for (i = 16; i + 4 <= im->n; i += 2) {
        uint16_t h1 = r16(im->b + i), h2 = r16(im->b + i + 2);
        uint32_t imm;
        int rd, back, len;
        if ((h1 & 0xFBF0) != 0xF2C0 || (h2 & 0x8000))
            continue;
        imm = ((uint32_t)(h1 & 0xF) << 12) | ((uint32_t)((h1 >> 10) & 1) << 11) | ((uint32_t)((h2 >> 12) & 7) << 8) | (h2 & 0xFF);
        if (imm != 0xFFFF)
            continue;
        rd = (h2 >> 8) & 0xF;
        for (back = 2; back <= 16; back += 2) {
            if (is_mov_zero(im->b + i - back, rd, &len) && back >= len) {
                int in_pf = r->pf.found && i >= r->pf.foff && i < r->pf.foff + (r->pf.size ? r->pf.size : 0x2000);
                if (r->nc < (int)(sizeof r->c / sizeof r->c[0])) {
                    r->c[r->nc].off = (uint32_t)(i - back);
                    r->c[r->nc].rd = rd;
                    r->c[r->nc].in_pf = in_pf;
                    r->nc++;
                }
                if (in_pf)
                    r->nc_pf++;
                break;
            }
        }
    }
    if (r->pf.found) {
        uint32_t end = r->pf.foff + (r->pf.size ? r->pf.size : 0x2000), o;
        for (o = (r->pf.foff + 3) & ~3u; o + 4 <= end && o + 4 <= im->n; o += 4)
            if (r32(im->b + o) == 0xFFFF0000u)
                r->lit_pf++;
    }
    if (!r->ok)
        r->verdict = "NOT_ELF";
    else if (r->stock_n == 1 && r->patch_n == 0)
        r->verdict = "STOCK_200MS";
    else if (r->patch_n == 1 && r->stock_n == 0)
        r->verdict = "PATCHED_10S";
    else if (r->stock_n > 1 || r->patch_n > 1 || (r->stock_n && r->patch_n))
        r->verdict = "AMBIGUOUS";
    else if (r->nc_pf > 0 || r->lit_pf > 0)
        r->verdict = "LIKELY_200MS_OTHER_LAYOUT";
    else if (r->pf.found)
        r->verdict = "NOT_FOUND_IN_PROCESSFRAMES";
    else
        r->verdict = "UNKNOWN";
}

static int cmd_scan(const char *lib, int quiet, struct scanres *out)
{
    struct image im;
    struct scanres r;
    int i;
    if (load_file(lib, &im) != 0) {
        if (!quiet)
            printf("file=%s\nerror=cannot read (%s)\nverdict=NO_FILE\n", lib, strerror(errno));
        if (out) {
            memset(out, 0, sizeof *out);
            out->verdict = "NO_FILE";
        }
        return 1;
    }
    scan_image(&im, &r);
    free(im.b);
    if (!quiet) {
        printf("file=%s\nsize=%zu\nsha256=%s\nmd5=%s (%s)\n", lib, r.size, r.sha, r.md5, known_lib(r.md5));
        printf("symbol.ProcessFrames=%s", r.pf.found ? r.pf.name : "(not found)");
        if (r.pf.found)
            printf(" vaddr=0x%x size=%u fileoff=0x%x", r.pf.vaddr, r.pf.size, r.pf.foff);
        printf("\nsymbol.NetSocket_Wait=%s\n", r.nsw.found ? r.nsw.name : "(not found)");
        printf("pattern.stock_200ms=%d", r.stock_n);
        if (r.stock_n)
            printf(" at 0x%x", r.stock_off);
        printf("\npattern.patched_10s=%d", r.patch_n);
        if (r.patch_n)
            printf(" at 0x%x", r.patch_off);
        printf("\ngeneric.mov0_movt_ffff=%d (inside ProcessFrames: %d)\n", r.nc, r.nc_pf);
        for (i = 0; i < r.nc && i < 16; i++)
            printf("  cand 0x%05x r%d%s\n", r.c[i].off, r.c[i].rd, r.c[i].in_pf ? "  <-- ProcessFrames" : "");
        printf("literal.0xffff0000_in_ProcessFrames=%d\n", r.lit_pf);
        printf("verdict=%s\n", r.verdict);
    }
    if (out)
        *out = r;
    if (strcmp(r.verdict, "STOCK_200MS") == 0 || strcmp(r.verdict, "LIKELY_200MS_OTHER_LAYOUT") == 0)
        return 0;
    if (strcmp(r.verdict, "PATCHED_10S") == 0)
        return 10;
    return 2;
}

/* ------------------------------------------------------------------ live memory */

struct memres {
    int procs;    /* processes mapping the lib */
    int stock, patched, other, unreadable;
};

static void cmd_mem(const char *lib, int quiet, struct memres *mr)
{
    struct scanres r;
    DIR *d;
    struct dirent *de;
    const char *base = strrchr(lib, '/') ? strrchr(lib, '/') + 1 : lib;
    uint32_t site;
    memset(mr, 0, sizeof *mr);
    cmd_scan(lib, 1, &r);
    if (r.stock_n == 1)
        site = r.stock_off;
    else if (r.patch_n == 1)
        site = r.patch_off;
    else {
        if (!quiet)
            printf("mem: no unique site in the file, nothing to compare\n");
        return;
    }
    d = opendir("/proc");
    if (!d)
        return;
    while ((de = readdir(d)) != NULL) {
        char path[64], line[512], comm[128] = "";
        FILE *f;
        int pid, seen = 0;
        if (!isdigit((unsigned char)de->d_name[0]))
            continue;
        pid = atoi(de->d_name);
        snprintf(path, sizeof path, "/proc/%d/cmdline", pid);
        f = fopen(path, "r");
        if (f) {
            size_t k = fread(comm, 1, sizeof comm - 1, f);
            comm[k] = 0;
            fclose(f);
        }
        snprintf(path, sizeof path, "/proc/%d/maps", pid);
        f = fopen(path, "r");
        if (!f)
            continue;
        while (fgets(line, sizeof line, f)) {
            unsigned long s, e, o;
            char perms[8];
            if (!strstr(line, base))
                continue;
            if (sscanf(line, "%lx-%lx %7s %lx", &s, &e, perms, &o) != 4)
                continue;
            if (perms[2] != 'x' || site < o || site + 10 > o + (e - s))
                continue;
            if (!seen) {
                uint8_t buf[10];
                int fd;
                char mp[64];
                seen = 1;
                mr->procs++;
                snprintf(mp, sizeof mp, "/proc/%d/mem", pid);
                fd = open(mp, O_RDONLY);
                if (fd < 0 || pread(fd, buf, 10, (off_t)(s + (site - o))) != 10) {
                    mr->unreadable++;
                    if (!quiet)
                        printf("mem pid=%d (%s): unreadable (%s)\n", pid, comm, strerror(errno));
                } else if (memcmp(buf, WAIT_STOCK, 10) == 0) {
                    mr->stock++;
                    if (!quiet)
                        printf("mem pid=%d (%s): 200ms (stock)\n", pid, comm);
                } else if (memcmp(buf, WAIT_PATCH, 10) == 0) {
                    mr->patched++;
                    if (!quiet)
                        printf("mem pid=%d (%s): 10s (patched in memory)\n", pid, comm);
                } else {
                    mr->other++;
                    if (!quiet)
                        printf("mem pid=%d (%s): other bytes %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n", pid, comm,
                               buf[0], buf[1], buf[2], buf[3], buf[4], buf[5], buf[6], buf[7], buf[8], buf[9]);
                }
                if (fd >= 0)
                    close(fd);
            }
        }
        fclose(f);
    }
    closedir(d);
    if (!quiet && mr->procs == 0)
        printf("mem: no running process maps %s (start CarPlay and run again)\n", base);
}

/* ------------------------------------------------------------------ event log */

static char g_logdir[256];
static char g_evpath[300];

static void ev(const char *fmt, ...)
{
    char ts[40], msg[2048];
    va_list ap;
    FILE *f;
    struct stat st;
    fmt_time(wall_ms(), ts, sizeof ts);
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (stat(g_evpath, &st) == 0 && st.st_size > 1024 * 1024) {
        char old[320];
        snprintf(old, sizeof old, "%s/events.1.log", g_logdir);
        rename(g_evpath, old);
    }
    f = fopen(g_evpath, "a");
    if (f) {
        fprintf(f, "%s %s\n", ts, msg);
        fclose(f);
    }
}

static void set_logdir(const char *d)
{
    snprintf(g_logdir, sizeof g_logdir, "%s", d);
    mkdir(g_logdir, 0755);
    snprintf(g_evpath, sizeof g_evpath, "%s/events.log", g_logdir);
}

/* ------------------------------------------------------------------ monitor */

#define TICK_MS 20
#define NBUCKET 100 /* 100 ms buckets, 10 s */
#define MAXIF 8

struct iface {
    char name[32];
    int used;
    uint64_t last_rx;
    int64_t last_change;   /* mono ms of last rx increase */
    uint64_t bucket[NBUCKET];
    int64_t bucket_t0;     /* mono ms of bucket[cur] start */
    int cur;
    /* follow-up after a stall */
    int pending;
    int64_t pend_at, pend_gap, pend_recover, pend_began;
    double pend_before;
};

static struct iface g_if[MAXIF];
static const char *g_sysnet = "/sys/class/net"; /* CPPROBE_SYSNET overrides, for host tests */

static int read_u64(const char *path, uint64_t *v)
{
    char b[64];
    int fd = open(path, O_RDONLY);
    ssize_t k;
    if (fd < 0)
        return -1;
    k = read(fd, b, sizeof b - 1);
    close(fd);
    if (k <= 0)
        return -1;
    b[k] = 0;
    *v = strtoull(b, NULL, 10);
    return 0;
}

static void refresh_ifaces(void)
{
    DIR *d = opendir(g_sysnet);
    struct dirent *de;
    int i;
    if (!d)
        return;
    while ((de = readdir(d)) != NULL) {
        int found = 0, slot = -1;
        if (de->d_name[0] == '.' || strcmp(de->d_name, "lo") == 0)
            continue;
        if (strncmp(de->d_name, "dummy", 5) == 0 || strncmp(de->d_name, "sit", 3) == 0 || strncmp(de->d_name, "ip6", 3) == 0 ||
            strncmp(de->d_name, "rmnet", 5) == 0 || strncmp(de->d_name, "ccmni", 5) == 0 || strncmp(de->d_name, "ppp", 3) == 0 ||
            strncmp(de->d_name, "tun", 3) == 0)
            continue; /* cellular modem / tunnels: not the phone link */
        for (i = 0; i < MAXIF; i++) {
            if (g_if[i].used && strcmp(g_if[i].name, de->d_name) == 0)
                found = 1;
            if (!g_if[i].used && slot < 0)
                slot = i;
        }
        if (!found && slot >= 0) {
            memset(&g_if[slot], 0, sizeof g_if[slot]);
            snprintf(g_if[slot].name, sizeof g_if[slot].name, "%s", de->d_name);
            g_if[slot].used = 1;
            g_if[slot].last_change = -1;
        }
    }
    closedir(d);
}

/* bytes per second over the `ms` milliseconds ending `ago` ms before the current bucket */
static double rate(const struct iface *f, int ms, int ago)
{
    int nb = ms / 100, skip = ago / 100, i;
    uint64_t sum = 0;
    if (nb + skip > NBUCKET - 1)
        nb = NBUCKET - 1 - skip;
    for (i = 1; i <= nb; i++)
        sum += f->bucket[(f->cur - skip - i + NBUCKET * 2) % NBUCKET];
    return nb > 0 ? (double)sum * 1000.0 / (nb * 100) : 0;
}

static void wireless_line(const char *ifn, char *out, size_t n)
{
    FILE *f = fopen("/proc/net/wireless", "r");
    char line[256];
    snprintf(out, n, "-");
    if (!f)
        return;
    while (fgets(line, sizeof line, f)) {
        char *p = line, *w = out;
        while (*p == ' ')
            p++;
        if (strncmp(p, ifn, strlen(ifn)) != 0 || p[strlen(ifn)] != ':')
            continue;
        /* collapse spaces */
        while (*p && *p != '\n' && (size_t)(w - out) < n - 1) {
            if (*p == ' ' && w > out && w[-1] == ' ') {
                p++;
                continue;
            }
            *w++ = *p++;
        }
        *w = 0;
        break;
    }
    fclose(f);
}

/* logcat */
static pid_t g_lc_pid = -1;
static int g_lc_fd = -1;
static int64_t g_lc_started;
static char g_lc_buf[8192];
static size_t g_lc_len;
#define CTX 40
static char g_ctx[CTX][300];
static int g_ctx_n, g_ctx_head;

static void lc_start(void)
{
    int p[2];
    const char *lc = getenv("CPPROBE_LOGCAT") ? getenv("CPPROBE_LOGCAT") : "/system/bin/logcat"; /* override: host tests */
    if (access(lc, X_OK) != 0 || pipe(p) != 0)
        return;
    g_lc_pid = fork();
    if (g_lc_pid == 0) {
        int nul = open("/dev/null", O_WRONLY);
        dup2(p[1], 1);
        if (nul >= 0)
            dup2(nul, 2);
        close(p[0]);
        close(p[1]);
        execl(lc, "logcat", "-v", "time", (char *)NULL);
        _exit(127);
    }
    close(p[1]);
    if (g_lc_pid < 0) {
        close(p[0]);
        return;
    }
    g_lc_fd = p[0];
    fcntl(g_lc_fd, F_SETFL, O_NONBLOCK);
    g_lc_started = mono_ms();
    g_lc_len = 0;
}

static void lc_stop(void)
{
    if (g_lc_fd >= 0)
        close(g_lc_fd);
    g_lc_fd = -1;
    if (g_lc_pid > 0) {
        kill(g_lc_pid, SIGTERM);
        waitpid(g_lc_pid, NULL, 0);
    }
    g_lc_pid = -1;
}

static int ci_has(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    for (; *hay; hay++)
        if (strncasecmp(hay, needle, n) == 0)
            return 1;
    return 0;
}

static const char *HIT_KEYS[] = {"-6722", "ProcessFrames", "ScreenStream", "Screen stream", "AirPlayReceiverSessionScreen", "NetSocket_Wait",
                                 "kTimeoutErr", "ScreenStream", "screen stream", NULL};
static const char *CTX_KEYS[] = {"carplay", "airplay", "dipo", "iap2", "screen", "wifi", "wlan", "hostapd", NULL};
static int g_hits;
static int64_t g_last_stop = -100000, g_last_start = -100000; /* mono ms of TccCarPlay screen stream logs */

static void lc_line(char *l)
{
    int i;
    size_t n = strlen(l);
    while (n && (l[n - 1] == '\r' || l[n - 1] == '\n'))
        l[--n] = 0;
    if (!n)
        return;
    if (mono_ms() - g_lc_started < 2000) /* skip the backlog logcat prints first */
        return;
    for (i = 0; HIT_KEYS[i]; i++)
        if (ci_has(l, HIT_KEYS[i])) {
            g_hits++;
            if (ci_has(l, "StopScreenStream") || ci_has(l, "stream stopped"))
                g_last_stop = mono_ms();
            else if (ci_has(l, "StartScreenStream") || ci_has(l, "stream started"))
                g_last_start = mono_ms();
            ev("LOG %.900s", l);
            return;
        }
    for (i = 0; CTX_KEYS[i]; i++)
        if (ci_has(l, CTX_KEYS[i])) {
            snprintf(g_ctx[g_ctx_head], sizeof g_ctx[0], "%s", l);
            g_ctx_head = (g_ctx_head + 1) % CTX;
            if (g_ctx_n < CTX)
                g_ctx_n++;
            return;
        }
}

static void lc_read(void)
{
    ssize_t k;
    if (g_lc_fd < 0)
        return;
    for (;;) {
        k = read(g_lc_fd, g_lc_buf + g_lc_len, sizeof g_lc_buf - 1 - g_lc_len);
        if (k == 0) { /* logcat ended (Android restarting) */
            lc_stop();
            return;
        }
        if (k < 0)
            return;
        g_lc_len += (size_t)k;
        g_lc_buf[g_lc_len] = 0;
        for (;;) {
            char *nl = memchr(g_lc_buf, '\n', g_lc_len);
            size_t used;
            if (!nl)
                break;
            *nl = 0;
            lc_line(g_lc_buf);
            used = (size_t)(nl - g_lc_buf) + 1;
            memmove(g_lc_buf, nl + 1, g_lc_len - used);
            g_lc_len -= used;
        }
        if (g_lc_len >= sizeof g_lc_buf - 1)
            g_lc_len = 0; /* overlong line, drop */
    }
}

static void dump_ctx(int last)
{
    int i, n = g_ctx_n < last ? g_ctx_n : last;
    for (i = n; i > 0; i--)
        ev("CTX %.290s", g_ctx[(g_ctx_head - i + CTX) % CTX]);
}

static volatile sig_atomic_t g_stop;
static void on_sig(int s) { (void)s; g_stop = 1; }

static int cmd_monitor(const char *logdir)
{
    const int gap_min = getenv("CPPROBE_GAP_MS") ? atoi(getenv("CPPROBE_GAP_MS")) : 150;
    const double min_rate = 20 * 1024; /* B/s: something is streaming */
    int64_t next_if = 0, next_lc = 0, last_ctx_dump = -100000, t;
    int i;
    struct scanres r;
    set_logdir(logdir);
    if (getenv("CPPROBE_SYSNET"))
        g_sysnet = getenv("CPPROBE_SYSNET");
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    signal(SIGPIPE, SIG_IGN);
    cmd_scan(DEFAULT_LIB, 1, &r);
    ev("START cpprobe %s pid=%d tz=%s gap_min_ms=%d lib_verdict=%s", VERSION, (int)getpid(), g_tzlabel, gap_min, r.verdict);
    printf("cpprobe monitor %s started, events -> %s\n", VERSION, g_evpath);
    fflush(stdout);
    while (!g_stop) {
        t = mono_ms();
        if (t >= next_if) {
            refresh_ifaces();
            next_if = t + 5000;
        }
        if (g_lc_fd < 0 && t >= next_lc) {
            lc_start();
            next_lc = t + 3000;
        }
        for (i = 0; i < MAXIF; i++) {
            struct iface *f = &g_if[i];
            char p[300];
            uint64_t rx;
            if (!f->used)
                continue;
            snprintf(p, sizeof p, "%s/%s/statistics/rx_bytes", g_sysnet, f->name);
            if (read_u64(p, &rx) != 0) {
                f->used = 0; /* interface went away */
                continue;
            }
            if (f->bucket_t0 == 0)
                f->bucket_t0 = t;
            while (t - f->bucket_t0 >= 100) {
                f->cur = (f->cur + 1) % NBUCKET;
                f->bucket[f->cur] = 0;
                f->bucket_t0 += 100;
                if (t - f->bucket_t0 > 100 * NBUCKET)
                    f->bucket_t0 = t; /* long sleep */
            }
            if (f->last_change < 0) {
                f->last_rx = rx;
                f->last_change = t;
                continue;
            }
            if (rx > f->last_rx) {
                int64_t gap = t - f->last_change;
                f->bucket[f->cur] += rx - f->last_rx;
                if (gap >= gap_min) {
                    /* rate in the 2 s before the gap began */
                    double before = rate(f, 2000, (int)gap + 100);
                    if (before >= min_rate) {
                        char wl[200];
                        char ts[40];
                        wireless_line(f->name, wl, sizeof wl);
                        fmt_time(wall_ms() - gap, ts, sizeof ts);
                        ev("STALL if=%s gap_ms=%lld began=%s rate_before_kBps=%.0f %s wireless=\"%s\"", f->name,
                           (long long)gap, ts + 11, before / 1024, gap >= 200 ? "OVER_200MS" : "under_200ms", wl);
                        if (gap >= 200 && t - last_ctx_dump > 10000) {
                            dump_ctx(12);
                            last_ctx_dump = t;
                        }
                        if (!f->pending) {
                            f->pending = 1;
                            f->pend_at = t + 5000;
                            f->pend_gap = gap;
                            f->pend_recover = t;
                            f->pend_began = t - gap;
                            f->pend_before = before;
                        }
                    }
                }
                f->last_rx = rx;
                f->last_change = t;
            } else if (rx < f->last_rx) { /* counter reset */
                f->last_rx = rx;
                f->last_change = t;
            }
            if (f->pending && t >= f->pend_at) {
                double after = rate(f, 3000, 0);
                char wl[200];
                const char *verdict;
                wireless_line(f->name, wl, sizeof wl);
                if (f->pend_before >= 150 * 1024 && after < 0.35 * f->pend_before) {
                    /* did the head unit itself stop the screen stream just before (screen switch)? */
                    int64_t d = f->pend_began - g_last_stop;
                    if (d >= -1500 && d <= 3000)
                        verdict = "RATE_DROPPED_AFTER_SCREEN_STOP(normal: head unit stopped the stream)";
                    else
                        verdict = "RATE_DROPPED_NO_SCREEN_STOP(freeze suspected: stream ended without a stop)";
                }
                else if (after < min_rate)
                    verdict = "NEARLY_IDLE";
                else
                    verdict = "RECOVERED";
                ev("AFTER if=%s gap_ms=%lld rate_before_kBps=%.0f rate_after_kBps=%.0f %s wireless=\"%s\"", f->name,
                   (long long)f->pend_gap, f->pend_before / 1024, after / 1024, verdict, wl);
                f->pending = 0;
            }
        }
        if (g_lc_fd >= 0) {
            struct pollfd pfd = {g_lc_fd, POLLIN, 0};
            int64_t left = TICK_MS - (mono_ms() - t);
            if (left > 0 && poll(&pfd, 1, (int)left) > 0)
                lc_read();
            else
                lc_read();
            left = TICK_MS - (mono_ms() - t);
            if (left > 0)
                usleep((useconds_t)left * 1000);
        } else {
            usleep(TICK_MS * 1000);
        }
        {
            int st;
            if (g_lc_pid > 0 && waitpid(g_lc_pid, &st, WNOHANG) == g_lc_pid) {
                g_lc_pid = -1;
                if (g_lc_fd >= 0)
                    close(g_lc_fd);
                g_lc_fd = -1;
            }
        }
    }
    lc_stop();
    ev("STOP");
    return 0;
}


/* ------------------------------------------------------------------ fix (memory only) */
/*
 * Turns the 200 ms frame-read wait into 10 s in every running process that maps the
 * library, the same 10 bytes as NEMESIS projection.carplay-aa and HMG-API PR #26, but
 * only in memory: the file on /system is never touched, so HMG-API / Korea Projection
 * md5 checks on the file still see the stock library. Nothing is written unless the
 * file holds the stock pattern exactly once and the process holds the stock bytes there.
 * The immediate (byte 0) is written before the movt (bytes 6..9): the in-between state
 * is 0xffff000a, which is as short as the stock value, never 0.
 */
#include <sys/ptrace.h>

static unsigned long long proc_start(int pid)
{
    char path[64], buf[1024], *p;
    FILE *f;
    int field;
    unsigned long long v = 0;
    snprintf(path, sizeof path, "/proc/%d/stat", pid);
    f = fopen(path, "r");
    if (!f)
        return 0;
    if (!fgets(buf, sizeof buf, f)) {
        fclose(f);
        return 0;
    }
    fclose(f);
    p = strrchr(buf, ')');
    if (!p)
        return 0;
    p += 2; /* now at field 3 (state) */
    for (field = 3; field < 22 && p; field++) {
        p = strchr(p, ' ');
        if (p)
            p++;
    }
    if (p)
        v = strtoull(p, NULL, 10);
    return v;
}

static int mem_read(int pid, unsigned long addr, uint8_t *b, size_t n)
{
    char mp[64];
    int fd, ok;
    snprintf(mp, sizeof mp, "/proc/%d/mem", pid);
    fd = open(mp, O_RDONLY);
    if (fd < 0)
        return -1;
    ok = pread(fd, b, n, (off_t)addr) == (ssize_t)n;
    close(fd);
    return ok ? 0 : -1;
}

static int write_procmem(int pid, unsigned long addr)
{
    char mp[64];
    int fd;
    snprintf(mp, sizeof mp, "/proc/%d/mem", pid);
    fd = open(mp, O_RDWR);
    if (fd < 0)
        return -1;
    if (pwrite(fd, WAIT_PATCH, 1, (off_t)addr) != 1 || pwrite(fd, WAIT_PATCH + 6, 4, (off_t)(addr + 6)) != 4) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    close(fd);
    return 0;
}

static int write_ptrace(int pid, unsigned long addr)
{
    unsigned long w0 = addr & ~3ul, w, last = (addr + 9) & ~3ul;
    int st, rc = 0;
    if (ptrace(PTRACE_ATTACH, pid, NULL, NULL) != 0)
        return -1;
    if (waitpid(pid, &st, __WALL) != pid) {
        ptrace(PTRACE_DETACH, pid, NULL, NULL);
        return -1;
    }
    /* word holding byte 0 first, then the rest */
    for (w = w0; w <= last && rc == 0; w += 4) {
        uint8_t b[4];
        long v;
        unsigned long k;
        int touched = 0;
        errno = 0;
        v = ptrace(PTRACE_PEEKTEXT, pid, (void *)w, NULL);
        if (errno) {
            rc = -1;
            break;
        }
        memcpy(b, &v, 4);
        for (k = 0; k < 4; k++) {
            unsigned long a = w + k;
            if (a >= addr && a < addr + 10 && (a == addr || a >= addr + 6)) {
                b[k] = WAIT_PATCH[a - addr];
                touched = 1;
            }
        }
        if (touched) {
            memcpy(&v, b, 4);
            if (ptrace(PTRACE_POKETEXT, pid, (void *)w, (void *)v) != 0)
                rc = -1;
        }
    }
    ptrace(PTRACE_DETACH, pid, NULL, NULL);
    return rc;
}

struct seen {
    int pid;
    unsigned long long start;
    int tries;
    int done;  /* PATCHED, ALREADY, REFUSE or FAIL: never touched again */
    int alive; /* seen in the current /proc scan */
    int gone;  /* was done, then disappeared (logged once) */
};

#define FIX_FAST_S 1
#define FIX_SLOW_S 300 /* full /proc scan once every process has a final result */
#define FIX_GONE_S 60  /* fast polling after a GONE, at most this long */
#define FIX_CHECK_S 60 /* liveness check of handled processes between full scans */

static int cmd_fix(const char *logdir, const char *lib, int once)
{
    struct scanres r;
    struct seen seen[64];
    int nseen = 0, patched_total = 0;
    int64_t gone_at = -1;
    const char *base = strrchr(lib, '/') ? strrchr(lib, '/') + 1 : lib;
    set_logdir(logdir);
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    memset(seen, 0, sizeof seen);
    cmd_scan(lib, 1, &r);
    ev("START cpprobe fix %s tz=%s file_verdict=%s md5=%s", VERSION, g_tzlabel, r.verdict, r.md5);
    printf("cpprobe fix %s: file %s, events -> %s\n", VERSION, r.verdict, g_evpath);
    fflush(stdout);
    if (strcmp(r.verdict, "STOCK_200MS") != 0) {
        if (strcmp(r.verdict, "PATCHED_10S") == 0)
            ev("IDLE the file itself already holds the 10 s wait; nothing to do");
        else
            ev("REFUSE the stock pattern is not in the file exactly once (%s); writing nothing", r.verdict);
        while (!g_stop && !once)
            sleep(60);
        return 0;
    }
    while (!g_stop) {
        DIR *d = opendir("/proc");
        struct dirent *de;
        int i, done_alive = 0, pending = 0, done_before = 0, done_after = 0;
        for (i = 0; i < nseen; i++) {
            seen[i].alive = 0;
            done_before += seen[i].done;
        }
        while (d && (de = readdir(d)) != NULL) {
            char path[64], line[512];
            FILE *f;
            int pid, idx = -1;
            unsigned long long st;
            unsigned long s = 0, e, o, addr = 0;
            char perms[8];
            if (!isdigit((unsigned char)de->d_name[0]))
                continue;
            pid = atoi(de->d_name);
            if (pid == getpid())
                continue;
            snprintf(path, sizeof path, "/proc/%d/maps", pid);
            f = fopen(path, "r");
            if (!f)
                continue;
            while (fgets(line, sizeof line, f)) {
                if (!strstr(line, base))
                    continue;
                if (sscanf(line, "%lx-%lx %7s %lx", &s, &e, perms, &o) != 4)
                    continue;
                if (perms[2] == 'x' && r.stock_off >= o && r.stock_off + 10 <= o + (e - s)) {
                    addr = s + (r.stock_off - o);
                    break;
                }
            }
            fclose(f);
            if (!addr)
                continue;
            st = proc_start(pid);
            for (i = 0; i < nseen; i++)
                if (seen[i].pid == pid && seen[i].start == st)
                    idx = i;
            if (idx >= 0) {
                seen[idx].alive = 1;
                if (seen[idx].done)
                    continue;
            } else {
                idx = nseen < 64 ? nseen++ : 63;
                seen[idx].pid = pid;
                seen[idx].start = st;
                seen[idx].tries = 0;
                seen[idx].done = 0;
                seen[idx].alive = 1;
                seen[idx].gone = 0;
            }
            {
                uint8_t b[10];
                char comm[128] = "";
                FILE *cf;
                snprintf(path, sizeof path, "/proc/%d/cmdline", pid);
                cf = fopen(path, "r");
                if (cf) {
                    size_t k = fread(comm, 1, sizeof comm - 1, cf);
                    comm[k] = 0;
                    fclose(cf);
                }
                if (mem_read(pid, addr, b, 10) != 0) {
                    if (++seen[idx].tries >= 3) {
                        seen[idx].done = 1;
                        ev("FAIL pid=%d (%s) cannot read memory: %s", pid, comm, strerror(errno));
                    }
                    continue;
                }
                if (memcmp(b, WAIT_PATCH, 10) == 0) {
                    seen[idx].done = 1;
                    ev("ALREADY pid=%d (%s) holds the 10 s wait", pid, comm);
                    continue;
                }
                if (memcmp(b, WAIT_STOCK, 10) != 0) {
                    seen[idx].done = 1;
                    ev("REFUSE pid=%d (%s) unexpected bytes at 0x%lx; writing nothing", pid, comm, addr);
                    continue;
                }
                {
                    const char *how = "procmem";
                    int ok = (!getenv("CPPROBE_FORCE_PTRACE") && write_procmem(pid, addr) == 0);
                    int e1 = errno;
                    if (!ok) {
                        how = "ptrace";
                        ok = (write_ptrace(pid, addr) == 0);
                    }
                    if (ok && mem_read(pid, addr, b, 10) == 0 && memcmp(b, WAIT_PATCH, 10) == 0) {
                        seen[idx].done = 1;
                        patched_total++;
                        ev("PATCHED pid=%d (%s) 200 ms -> 10 s via %s at 0x%lx (file offset 0x%x)", pid, comm, how, addr, r.stock_off);
                    } else if (++seen[idx].tries >= 3) {
                        seen[idx].done = 1;
                        ev("FAIL pid=%d (%s) could not write (procmem: %s, ptrace: %s)", pid, comm, strerror(e1), strerror(errno));
                    }
                }
            }
        }
        if (d)
            closedir(d);
        if (once)
            break;
        for (i = 0; i < nseen; i++) {
            if (seen[i].alive && seen[i].done)
                done_alive = 1;
            else if (seen[i].alive)
                pending = 1;
            else if (seen[i].done && !seen[i].gone) {
                seen[i].gone = 1;
                gone_at = mono_ms();
                ev("GONE pid=%d exited; polling every %d s for its successor", seen[i].pid, FIX_FAST_S);
            }
            done_after += seen[i].done;
        }
        /* fast polling after a GONE ends when a process reaches a final result (its
           successor was handled) or after 60 s */
        if (gone_at >= 0 && (done_after > done_before || mono_ms() - gone_at >= FIX_GONE_S * 1000))
            gone_at = -1;
        if (!done_alive || pending || gone_at >= 0) {
            /* no final result yet, or a handled process exited in the last 60 s */
            sleep(FIX_FAST_S);
            continue;
        }
        /* every process holding the library has a final result (PATCHED, ALREADY, REFUSE
           or FAIL): the full /proc scan waits 5 min, but those processes are checked every
           minute (one /proc/<pid>/stat each), and the scan runs at once when one exits,
           so a restarted DiPO is caught within about a minute */
        {
            int k, exited = 0;
            for (k = 0; k < FIX_SLOW_S && !g_stop && !exited; k += FIX_CHECK_S) {
                sleep(FIX_CHECK_S);
                for (i = 0; i < nseen; i++)
                    if (seen[i].alive && seen[i].done && proc_start(seen[i].pid) != seen[i].start)
                        exited = 1;
            }
        }
    }
    ev("STOP fix patched=%d", patched_total);
    return 0;
}

static int cmd_fixstatus(const char *lib)
{
    struct memres mr;
    struct scanres r;
    cmd_scan(lib, 1, &r);
    cmd_mem(lib, 1, &mr);
    if (strcmp(r.verdict, "STOCK_200MS") != 0 && strcmp(r.verdict, "PATCHED_10S") != 0) {
        printf("적용 안 함: 순정 패턴이 파일에 정확히 한 번 있지 않음 (%s)\n", r.verdict);
        return 0;
    }
    if (mr.procs == 0)
        printf("CarPlay 프로세스가 아직 없음 (시동 후 다시 확인)\n");
    else if (mr.patched && !mr.stock)
        printf("적용됨: 실행 중 메모리 10초 (%d개 프로세스)\n", mr.patched);
    else if (mr.stock)
        printf("아직 200ms: %d개 프로세스 미적용 (로그 확인)\n", mr.stock);
    else
        printf("메모리 읽기 실패/다른 값\n");
    printf("파일은 순정 그대로 (%s)\n", r.verdict);
    return 0;
}

/* ------------------------------------------------------------------ summary */

static int cmd_summary(const char *logdir, const char *lib)
{
    struct scanres r;
    struct memres mr;
    FILE *f;
    char line[2048], last_boot[40] = "";
    int stalls = 0, over = 0, drops = 0, hits = 0, maxgap = 0, marks = 0, suspect = 0, normal = 0;
    set_logdir(logdir);
    cmd_scan(lib, 1, &r);
    cmd_mem(lib, 1, &mr);
    f = fopen(g_evpath, "r");
    if (f) {
        while (fgets(line, sizeof line, f)) {
            char *p;
            if (strstr(line, " START cpprobe")) { /* count since the last service start */
                stalls = over = drops = hits = maxgap = marks = suspect = normal = 0;
                snprintf(last_boot, sizeof last_boot, "%.19s", line);
                continue;
            }
            if (strstr(line, " STALL ")) {
                stalls++;
                if (strstr(line, "OVER_200MS"))
                    over++;
                p = strstr(line, "gap_ms=");
                if (p && atoi(p + 7) > maxgap)
                    maxgap = atoi(p + 7);
            } else if (strstr(line, " AFTER ") && strstr(line, "RATE_DROPPED")) {
                drops++;
                if (strstr(line, "NO_SCREEN_STOP"))
                    suspect++;
                else if (strstr(line, "AFTER_SCREEN_STOP"))
                    normal++;
            } else if (strstr(line, " LOG ")) {
                hits++;
            } else if (strstr(line, " MARK ")) {
                marks++;
            }
        }
        fclose(f);
    }
    if (strcmp(r.verdict, "STOCK_200MS") == 0)
        printf("200ms 타임아웃: 있음 (해외판과 같은 코드)\n");
    else if (strcmp(r.verdict, "LIKELY_200MS_OTHER_LAYOUT") == 0)
        printf("200ms 타임아웃: 있을 가능성 높음 (코드 배치 다름)\n");
    else if (strcmp(r.verdict, "PATCHED_10S") == 0)
        printf("200ms 타임아웃: 이미 10초로 패치됨\n");
    else
        printf("200ms 타임아웃: 확인 불가 (%s)\n", r.verdict);
    if (mr.procs) {
        if (mr.patched)
            printf("실행 중 메모리: 10초로 패치됨\n");
        else if (mr.stock)
            printf("실행 중 메모리: 200ms (순정)\n");
        else
            printf("실행 중 메모리: 읽기 실패/다른 값\n");
    }
    printf("부팅 후 Wi-Fi 수신 정지: %d회 (200ms 이상 %d회, 최장 %dms)\n", stalls, over, maxgap);
    printf("정지 뒤 수신량 급감: %d회 (화면 전환 %d회, 원인 불명=멈춤 의심 %d회)\n", drops, normal, suspect);
    (void)marks;
    (void)last_boot;
    return 0;
}

static int cmd_mark(const char *logdir, const char *note)
{
    set_logdir(logdir);
    ev("MARK user %s", note ? note : "");
    return 0;
}

/* ------------------------------------------------------------------ main */

int main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "";
    tz_init();
    if (strcmp(cmd, "scan") == 0)
        return cmd_scan(argc > 2 ? argv[2] : DEFAULT_LIB, 0, NULL);
    if (strcmp(cmd, "mem") == 0) {
        struct memres mr;
        cmd_mem(argc > 2 ? argv[2] : DEFAULT_LIB, 0, &mr);
        return 0;
    }
    if (strcmp(cmd, "monitor") == 0 && argc > 2)
        return cmd_monitor(argv[2]);
    if (strcmp(cmd, "summary") == 0 && argc > 2)
        return cmd_summary(argv[2], argc > 3 ? argv[3] : DEFAULT_LIB);
    if (strcmp(cmd, "fix") == 0 && argc > 2)
        return cmd_fix(argv[2], argc > 3 ? argv[3] : DEFAULT_LIB, 0);
    if (strcmp(cmd, "fixonce") == 0 && argc > 2)
        return cmd_fix(argv[2], argc > 3 ? argv[3] : DEFAULT_LIB, 1);
    if (strcmp(cmd, "fixstatus") == 0)
        return cmd_fixstatus(argc > 2 ? argv[2] : DEFAULT_LIB);
    if (strcmp(cmd, "mark") == 0 && argc > 2)
        return cmd_mark(argv[2], argc > 3 ? argv[3] : NULL);
    if (strcmp(cmd, "stamp") == 0) {
        time_t s = time(NULL);
        struct tm tm;
        localtime_r(&s, &tm);
        printf("%04d%02d%02d-%02d%02d%02d\n", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
        return 0;
    }
    if (strcmp(cmd, "version") == 0) {
        printf("cpprobe %s\n", VERSION);
        return 0;
    }
    fprintf(stderr, "usage: cpprobe scan|mem [lib] | monitor <dir> | summary <dir> [lib] | mark <dir> [note] | stamp | version\n");
    return 1;
}
