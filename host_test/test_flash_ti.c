// Host tests for flash_ti (owner: task-B): HEX/CCFG checks + a fake TI ROM BSL (in-memory flash).
// Also a check tool: `test_flash_ti --check <file.hex>...` dry-runs real files and prints one line each.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "zb_flash.h"
#include "zb_radio_fw.h"
#include "zb_flash_int.h"

static int fails, passes;
#define CHECK(c)                                                                                   \
    do {                                                                                           \
        if (c)                                                                                     \
            passes++;                                                                              \
        else {                                                                                     \
            fails++;                                                                               \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                    \
        }                                                                                          \
    } while (0)

// ---------------------------------------------------------------- fake BSL device
#define FL_MAX 0x280000
static struct {
    uint8_t *fl;
    uint32_t size, pg, base; // flash bytes, page size, base address (CC2538 0x200000)
    int cc2538;
    uint8_t in[300];
    int in_n, swallow;
    uint8_t out[512];
    int out_r, out_w;
    uint8_t status;
    uint32_t dl_a, dl_n;
    int ops, ccfg_first_op, last_other_op, ccfg_erases, bad_writes;
    int m33, nacks, main_crc_op, ccfg_fail; // CC26x4: CCFG sector at 0x50000000, write-protect word
    uint8_t cf[0x800], wp[4];
} D;
#define CF 0x50000000u

static void d_out(const uint8_t *b, int n)
{
    for (int i = 0; i < n; i++)
        D.out[D.out_w++ % sizeof(D.out)] = b[i];
}
static void d_ack(int ok) { d_out((const uint8_t[]){0x00, ok ? 0xCC : 0x33}, 2); }
static void d_rsp(const uint8_t *b, int n)
{
    uint8_t h[2] = {(uint8_t)(n + 2), 0};
    for (int i = 0; i < n; i++)
        h[1] += b[i];
    d_out(h, 2);
    d_out(b, n);
    D.swallow = 2;
}
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint8_t *d_mem(uint32_t a, uint32_t n)
{
    if (D.m33 && a >= CF && a + n <= CF + 0x800)
        return D.cf + (a - CF);
    if (D.m33 && a == 0x58030004 && n == 4)
        return D.wp;
    return a >= D.base && a + n <= D.base + D.size ? D.fl + (a - D.base) : NULL;
}
static void d_touch(uint32_t a)
{
    D.ops++;
    if (D.m33 ? a >= CF : a >= D.base + D.size - D.pg) {
        if (!D.ccfg_first_op)
            D.ccfg_first_op = D.ops;
    } else
        D.last_other_op = D.ops;
}

static void d_cmd(const uint8_t *c, int n)
{
    D.status = 0x40;
    switch (c[0]) {
    case 0x28:
        d_ack(1);
        if (D.m33)
            d_rsp((const uint8_t[]){0x12, 0x0A, 0xF0, 0x00}, 4);
        else
            d_rsp((const uint8_t[]){0, 0, D.cc2538 ? 0xB9 : 0x3B, D.cc2538 ? 0x64 : 0x30}, 4);
        return;
    case 0x2A: {
        uint32_t a = rd32(c + 1), len = c[6] * 4u;
        uint8_t *m = c[5] == 1 ? d_mem(a, len) : NULL;
        d_ack(1);
        if (!m) {
            D.status = 0x42;
            d_rsp((const uint8_t[]){0}, 1);
        } else
            d_rsp(m, (int)len);
        return;
    }
    case 0x23: d_ack(1); d_rsp(&D.status, 1); return;
    case 0x26: {
        uint32_t a = rd32(c + 1), len = D.cc2538 ? rd32(c + 5) : D.pg;
        uint8_t *m = d_mem(a, len);
        if (!m || a % D.pg || len != D.pg)
            D.status = 0x42;
        else {
            memset(m, 0xFF, len);
            d_touch(a);
            if (D.m33 ? a >= CF : a >= D.base + D.size - D.pg)
                D.ccfg_erases++;
        }
        d_ack(1);
        return;
    }
    case 0x21:
        D.dl_a = rd32(c + 1), D.dl_n = rd32(c + 5);
        if (D.dl_a % 4 || D.dl_n % 4 || !d_mem(D.dl_a, D.dl_n))
            D.status = 0x42;
        d_ack(1);
        return;
    case 0x24: {
        int len = n - 1;
        uint8_t *m = d_mem(D.dl_a, (uint32_t)len);
        if (!m || (uint32_t)len > D.dl_n) {
            D.status = 0x42;
        } else {
            d_touch(D.dl_a);
            for (int i = 0; i < len; i++) {
                if ((m[i] & c[1 + i]) != c[1 + i])
                    D.bad_writes++; // writing 1 over 0: page was not erased
                m[i] &= c[1 + i];
                if (D.ccfg_fail && D.dl_a >= CF && D.dl_a + i == CF + 0x40) {
                    D.ccfg_fail--;
                    m[i] ^= 1; // simulated bad write: CRC must catch it
                }
            }
            D.dl_a += len, D.dl_n -= len;
        }
        d_ack(1);
        return;
    }
    case 0x27: {
        uint32_t a = rd32(c + 1), len = rd32(c + 5);
        uint8_t *m = d_mem(a, len);
        uint32_t crc = m ? zb_crc32_update(0, m, len) : 0;
        if (D.m33 && a < CF)
            D.main_crc_op = ++D.ops;
        d_ack(1);
        d_rsp((const uint8_t[]){crc >> 24, crc >> 16, crc >> 8, crc}, 4);
        return;
    }
    case 0x25: d_ack(1); return;
    default: D.nacks++, d_ack(0); // incl. 0x2C bank erase: never expected
    }
}

static int f_write(void *ctx, const uint8_t *d, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t b = d[i];
        if (D.swallow) { // host ACK of our response
            D.swallow--;
            continue;
        }
        if (D.in_n == 0 && b == 0x55) {
            static int s55;
            if (++s55 == 2) {
                s55 = 0;
                d_ack(1);
            }
            continue;
        }
        if (D.in_n == 0 && b == 0)
            continue;
        D.in[D.in_n++] = b;
        if (D.in_n >= 2 && D.in_n == D.in[0]) {
            uint8_t s = 0;
            for (int k = 2; k < D.in_n; k++)
                s += D.in[k];
            if (s == D.in[1])
                d_cmd(D.in + 2, D.in_n - 2);
            else
                d_ack(0);
            D.in_n = 0;
        }
    }
    return (int)n;
}
static int f_read(void *ctx, uint8_t *d, size_t max, int ms)
{
    int n = 0;
    while ((size_t)n < max && D.out_r < D.out_w)
        d[n++] = D.out[D.out_r++ % sizeof(D.out)];
    return n;
}
static bool f_line(void *ctx, zb_radio_line_t l, int st) { return true; }
static void f_delay(void *ctx, int ms) {}
static const zb_radio_io_t IO = {.write = f_write, .read = f_read, .line = f_line, .delay_ms = f_delay};

static void dev_reset(int cls) // 352 / 704 / 2538
{
    free(D.fl);
    memset(&D, 0, sizeof(D));
    D.cc2538 = cls == 2538;
    D.size = cls == 2538 ? 0x80000 : cls == 704 ? 0xB0000 : 0x58000;
    D.base = cls == 2538 ? 0x200000 : 0;
    D.pg = cls == 2538 ? 0x800 : 0x2000;
    D.fl = malloc(D.size);
    memset(D.fl, 0x5A, D.size); // old firmware: not erased
}

static void ccfg_default(uint8_t *cf) // plausible TI CC2674 CCFG (0x7C bytes used, rest blank)
{
    memset(cf, 0xFF, 0x800);
    for (int k = 0; k < 0x7C; k++)
        cf[k] = (uint8_t)(0x30 + k);
    memset(cf + 0x18, 0xFF, 8);                                           // secondary IEEE blank
    cf[0x28] = 0xC5, cf[0x29] = 15, cf[0x2A] = 0xFE, cf[0x2B] = 0xC5;     // BL_CONFIG
    memset(cf + 0x2C, 0xFF, 8);                                           // ERASE_CONF
}

static void dev_m33(void) // CC2674P10: 1 MB main, 2 KB sectors, live CCFG with a device IEEE
{
    dev_reset(352);
    free(D.fl);
    D.m33 = 1, D.size = 0x100000, D.pg = 0x800;
    D.fl = malloc(D.size);
    memset(D.fl, 0x5A, D.size);
    ccfg_default(D.cf);
    memset(D.cf + 0x100, 0x77, 16); // live bytes beyond the image CCFG: must survive
    memcpy(D.cf + 0x18, (const uint8_t[]){1, 2, 3, 4, 5, 6, 7, 8}, 8);
}

// ---------------------------------------------------------------- HEX generator
static uint8_t *img; // image (0xFF = no data), indexed from 0 (CC2538: from 0x200000)
static uint32_t img_base, img_size;
static char *hex;
static size_t hex_n;
static uint8_t img_cf[0x7C];
static int img_m33;

static void img_new(int cls, int pin, int enabled, int level)
{
    free(img);
    img_base = cls == 2538 ? 0x200000 : 0;
    img_size = cls == 2538 ? 0x80000 : cls == 704 ? 0xB0000 : cls == 1024 ? 0x100000 : 0x58000;
    img_m33 = cls == 1024;
    img = malloc(img_size);
    memset(img, 0xFF, img_size);
    srand(7);
    for (uint32_t a = 0; a < 0x3010; a++) // code, crosses a page
        img[a] = (uint8_t)rand();
    for (uint32_t a = 0x10002; a < 0x10405; a++) // unaligned island
        img[a] = (uint8_t)rand();
    img[0x10420] = 0x11; // small gap (filled with 0xFF)
    if (img_m33) {
        uint8_t t[0x800];
        ccfg_default(t);
        memcpy(img_cf, t, 0x7C);
        img_cf[0x28] = enabled ? 0xC5 : 0x00, img_cf[0x29] = (uint8_t)pin;
        img[0xC1234] = 0x42; // beyond 704K: 1 MB class
    } else if (cls == 2538) {
        memset(img + 0x7FFD4, 0xFF, 4);
        img[0x7FFD7] = (uint8_t)(0xE0 | (enabled ? 0x10 : 0) | (level ? 8 : 0) | (pin & 7));
        img[0x7FFD8] = 0x00, img[0x7FFD9] = 0x00, img[0x7FFDA] = 0x20, img[0x7FFDB] = 0x00;
    } else {
        uint32_t c = img_size - 0x58;
        for (uint32_t k = 0; k < 0x58; k++)
            img[c + k] = (uint8_t)(0xA0 + k);
        img[c + 0x30] = enabled ? 0xC5 : 0x00, img[c + 0x31] = (uint8_t)pin, img[c + 0x32] = (uint8_t)level,
                   img[c + 0x33] = 0xC5;
    }
}

static void hex_line(uint8_t type, uint16_t off, const uint8_t *d, int n)
{
    uint8_t s = (uint8_t)(n + (off >> 8) + off + type);
    hex_n += snprintf(hex + hex_n, 64, ":%02X%04X%02X", n, off, type);
    for (int i = 0; i < n; i++)
        hex_n += snprintf(hex + hex_n, 64, "%02X", d[i]), s += d[i];
    hex_n += snprintf(hex + hex_n, 64, "%02X\r\n", (uint8_t)-s);
}

static void hex_make(void)
{
    free(hex);
    hex = malloc(img_size * 3 + 4096);
    hex_n = 0;
    uint32_t ext = 0xFFFFFFFF;
    for (uint32_t i = 0; i < img_size; i += 16) {
        int n = 0, st = -1;
        for (int k = 0; k < 16; k++)
            if (img[i + k] != 0xFF || (st >= 0 && k < 16)) {
                if (st < 0)
                    st = k;
                n = k - st + 1;
            }
        if (st < 0)
            continue;
        while (n && img[i + st + n - 1] == 0xFF)
            n--;
        uint32_t a = img_base + i + st;
        if (a >> 16 != ext) {
            ext = a >> 16;
            hex_line(4, 0, (const uint8_t[]){ext >> 8, ext}, 2);
        }
        hex_line(0, a & 0xFFFF, img + i + st, n);
    }
    if (img_m33) {
        hex_line(4, 0, (const uint8_t[]){0x50, 0x00}, 2);
        for (int o = 0; o < 0x7C; o += 16)
            hex_line(0, (uint16_t)o, img_cf + o, 0x7C - o < 16 ? 0x7C - o : 16);
    }
    hex_line(1, 0, NULL, 0);
}

static int hex_load(const char *path) // real file into hex + img (main) / img_cf
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    free(hex);
    hex = malloc(4u << 20);
    hex_n = fread(hex, 1, (4u << 20) - 1, f);
    hex[hex_n] = 0;
    fclose(f);
    free(img);
    img_base = 0, img_size = 0x100000, img_m33 = 1;
    img = malloc(img_size);
    memset(img, 0xFF, img_size);
    memset(img_cf, 0xFF, sizeof(img_cf));
    uint32_t base = 0;
    for (char *l = hex; (l = strchr(l, ':')); l++) {
        unsigned n, off, t, b;
        if (sscanf(l, ":%2x%4x%2x", &n, &off, &t) != 3)
            return -1;
        if ((t == 2 || t == 4) && sscanf(l + 9, "%4x", &b) == 1)
            base = b << (t == 2 ? 4 : 16);
        for (unsigned i = 0; t == 0 && i < n; i++) {
            sscanf(l + 9 + 2 * i, "%2x", &b);
            uint32_t a = base + off + i;
            if (a < img_size)
                img[a] = (uint8_t)b;
            else if (a >= CF && a < CF + 0x7C)
                img_cf[a - CF] = (uint8_t)b;
        }
    }
    return 0;
}

// ---------------------------------------------------------------- runner
static int run(const char *chip, bool dry, bool force, uint32_t expect, size_t chunk, size_t stop_at,
               zb_fw_check_t *c)
{
    zb_flash_cfg_t cfg = {.io = dry ? NULL : &IO, .dry_run = dry, .force = force, .chip = chip, .bl_pin = -1,
                          .bl_level = -1, .expect_crc32 = expect};
    zb_flash_t *j = zb_flash_begin(&cfg, c);
    if (!j)
        return -2;
    size_t lim = stop_at ? stop_at : hex_n;
    for (size_t o = 0; o < lim; o += chunk) {
        size_t n = lim - o < chunk ? lim - o : chunk;
        if (o == 0 && n < 16)
            n = 16;
        if (zb_flash_feed(j, (const uint8_t *)hex + o, n) < 0)
            return zb_flash_end(j, true), -1;
        if (o == 0 && n == 16 && chunk < 16)
            o = 16 - chunk;
    }
    return zb_flash_end(j, stop_at != 0);
}

static bool flash_eq_img(void)
{
    for (uint32_t a = 0; a < img_size; a++)
        if (img[a] != 0xFF && D.fl[a] != img[a])
            return printf("  diff at 0x%X: %02X != %02X\n", a + img_base, D.fl[a], img[a]), false;
    return true;
}

static void test_valid(size_t chunk)
{
    zb_fw_check_t c;
    img_new(352, 15, 1, 0);
    hex_make();
    CHECK(run("CC2652P2_other", true, false, 0, chunk, 0, &c) == 0);
    CHECK(!strcmp(c.family, "CC26X2-352K") && c.bl_pin == 15 && c.bl_level == 0 && c.bl_enabled && !c.err[0]);
    uint32_t crc = c.crc32;
    dev_reset(352);
    int r = run("CC2652P2_other", false, false, crc, chunk, 0, &c);
    CHECK(r == 0);
    if (r)
        printf("  err: %s\n", c.err);
    CHECK(flash_eq_img());
    CHECK(D.ccfg_erases == 1 && D.ccfg_first_op > D.last_other_op && !D.bad_writes);
    CHECK(D.fl[0x3010] == 0xFF && D.fl[0x4000] == 0x5A); // erased page tail; untouched page keeps old data
}

static void test_refusals(void)
{
    zb_fw_check_t c;
    img_new(352, 14, 1, 0);
    hex_make();
    CHECK(run("CC2652R", true, true, 0, 4096, 0, &c) < 0 && strstr(c.err, "BL pin 14"));
    img_new(352, 15, 0, 0);
    hex_make();
    CHECK(run("CC2652R", true, true, 0, 4096, 0, &c) < 0 && strstr(c.err, "disables"));
    img_new(352, 15, 1, 1);
    hex_make();
    CHECK(run("CC2652R", true, false, 0, 4096, 0, &c) == 0 && c.bl_level == 1 && strstr(c.warn, "level"));
    img_new(352, 15, 1, 0); // bad checksum
    hex_make();
    char *p = strstr(hex, "\r\n:10") + 12;
    *p = *p == '0' ? '1' : '0';
    CHECK(run("CC2652R", true, false, 0, 4096, 0, &c) < 0 && strstr(c.err, "checksum"));
    hex_make(); // unsorted: swap the 2nd and 3rd data lines (same length)
    char *l1 = strstr(hex, "\r\n:10") + 2, *l2 = strstr(l1, "\r\n:10") + 2, *l3 = strstr(l2, "\r\n") + 2;
    size_t ln = (size_t)(l2 - l1);
    if ((size_t)(l3 - l2) == ln) {
        char t[64];
        memcpy(t, l1, ln), memcpy(l1, l2, ln), memcpy(l2, t, ln);
    }
    CHECK(run("CC2652R", true, false, 0, 4096, 0, &c) < 0 && strstr(c.err, "not sorted"));
    hex_make(); // no CCFG
    char *cc = strstr(hex, ":020000040005");
    strcpy(cc, ":00000001FF\r\n");
    hex_n = strlen(hex);
    CHECK(run("CC2652R", true, false, 0, 4096, 0, &c) < 0 && strstr(c.err, "no CCFG"));
    // P7 file on CC2652R: refused, even with force; write with force refused before CCFG
    img_new(704, 15, 1, 0);
    hex_make();
    CHECK(run("CC2652R", true, false, 0, 4096, 0, &c) < 0 && strstr(c.err, "704K"));
    CHECK(run("CC2652R", true, true, 0, 4096, 0, &c) < 0 && strstr(c.err, "704K"));
    CHECK(run("CC2652P7", true, false, 0, 4096, 0, &c) == 0 && !strcmp(c.family, "CC26X2-704K"));
    CHECK(run("CC1352P7", true, false, 0, 4096, 0, &c) == 0);
    CHECK(run(NULL, true, false, 0, 4096, 0, &c) == 0 && strstr(c.warn, "unknown"));
    dev_reset(352);
    CHECK(run("CC2652R", false, true, 0, 4096, 0, &c) < 0 && D.ccfg_erases == 0);
    // P7 write on a 704K chip
    dev_reset(704);
    CHECK(run("CC2652P7", false, false, 0, 4096, 0, &c) == 0 && flash_eq_img() && D.ccfg_erases == 1);
    // write without a known chip
    CHECK(run("", false, false, 0, 4096, 0, &c) < 0 && strstr(c.err, "chip unknown"));
}

static void test_crc_abort(void)
{
    zb_fw_check_t c;
    img_new(352, 15, 1, 0);
    hex_make();
    dev_reset(352);
    CHECK(run("CC2652RB", false, false, 0x12345678, 4096, 0, &c) < 0 && strstr(c.err, "crc"));
    CHECK(D.ccfg_erases == 0 && D.fl[0x57FD8] == 0x5A);
    dev_reset(352);
    CHECK(run("CC2652RB", false, false, 0, 7, hex_n / 2, &c) < 0);
    CHECK(D.ccfg_erases == 0 && D.fl[0x57FD8] == 0x5A && D.ops > 0);
}

static void test_cc2538(void)
{
    zb_fw_check_t c;
    img_new(2538, 7, 1, 0);
    hex_make();
    CHECK(run("CC2538", true, false, 0, 4096, 0, &c) == 0 && !strcmp(c.family, "CC2538") && c.bl_pin == 7);
    dev_reset(2538);
    int r = run("CC2538", false, false, c.crc32, 4096, 0, &c);
    CHECK(r == 0 && flash_eq_img() && D.ccfg_erases == 1 && D.ccfg_first_op > D.last_other_op);
    if (r)
        printf("  err: %s\n", c.err);
    img_new(2538, 7, 0, 0);
    hex_make();
    CHECK(run("CC2538", true, false, 0, 4096, 0, &c) < 0 && strstr(c.err, "disables"));
    img_new(2538, 7, 1, 0);
    hex_make();
    CHECK(run("CC2652P7", true, false, 0, 4096, 0, &c) < 0);
}

// CC26x4: main written page by page, no bank erase, CCFG last after the main CRC, live IEEE and tail kept
static void m33_write_ok(const char *what, uint32_t crc)
{
    zb_fw_check_t c;
    dev_m33();
    uint8_t live[0x800];
    memcpy(live, D.cf, sizeof(live));
    int r = run("CC2674P10", false, false, crc, 4096, 0, &c);
    if (r)
        printf("  %s err: %s\n", what, c.err);
    CHECK(r == 0 && flash_eq_img() && !D.bad_writes && !D.nacks);
    CHECK(D.ccfg_erases == 1 && D.ccfg_first_op > D.main_crc_op && D.main_crc_op > D.last_other_op);
    uint8_t want[0x800];
    memcpy(want, live, sizeof(want));
    memcpy(want, img_cf, 0x7C);
    memcpy(want + 0x18, live + 0x18, 8); // device secondary IEEE kept
    CHECK(!memcmp(D.cf, want, 0x800));
    CHECK(D.cf[0x28] == 0xC5 && D.cf[0x29] == 15 && D.cf[0x2B] == 0xC5);
}

static void m33_refused(const char *why, const char *err, bool ccfg_touched_ok)
{
    zb_fw_check_t c;
    uint8_t live[0x800];
    memcpy(live, D.cf, sizeof(live));
    int r = run("CC2674P10", false, false, 0, 4096, 0, &c);
    bool ok = r < 0 && strstr(c.err, err) && (ccfg_touched_ok || (D.ccfg_erases == 0 && !memcmp(live, D.cf, 0x800)));
    if (!ok)
        printf("  %s: r=%d err=%s erases=%d\n", why, r, c.err, D.ccfg_erases);
    CHECK(ok);
}

static void test_m33(void)
{
    zb_fw_check_t c;
    img_new(1024, 15, 1, 0);
    hex_make();
    CHECK(run("CC2674P10", true, false, 0, 4096, 0, &c) == 0 && !strcmp(c.family, "CC2674-1M") && c.bl_pin == 15);
    m33_write_ok("synthetic", c.crc32);
    // refusals before any erase (live state)
    dev_m33();
    D.wp[0] = 1;
    m33_refused("live WP", "write protected", false);
    CHECK(D.fl[0] == 0x5A); // nothing erased
    dev_m33();
    D.cf[0x2C] = 0xFE; // live ERASE_CONF: bank erase disabled
    m33_refused("live erase conf", "disables erase", false);
    dev_m33();
    D.cf[0x28] = 0x00;
    m33_refused("live BL off", "no ROM bootloader", false);
    // refusals from the image (after main, before CCFG: old CCFG kept)
    img_cf[0x30] = 0xFE; // image ERASE_CONF1
    hex_make();
    CHECK(run("CC2674P10", true, false, 0, 4096, 0, &c) < 0 && strstr(c.err, "disables erase"));
    img_new(1024, 15, 1, 0);
    img_cf[0x50] ^= 0x10; // protection range changed
    hex_make();
    dev_m33();
    m33_refused("prot range", "protection", false);
    img_new(1024, 15, 1, 0);
    img_cf[0x2A] = 0x01; // BL level differs from the live config
    hex_make();
    dev_m33();
    m33_refused("bl config", "bootloader config", false);
    img_new(1024, 14, 1, 0);
    hex_make();
    CHECK(run("CC2674P10", true, false, 0, 4096, 0, &c) < 0 && strstr(c.err, "BL pin 14"));
    img_new(1024, 15, 0, 0);
    hex_make();
    CHECK(run("CC2674P10", true, false, 0, 4096, 0, &c) < 0 && strstr(c.err, "disables"));
    // CCFG CRC mismatch: one retry succeeds; two bad writes fail (chip stays in BSL)
    img_new(1024, 15, 1, 0);
    hex_make();
    dev_m33();
    D.ccfg_fail = 1;
    CHECK(run("CC2674P10", false, false, 0, 4096, 0, &c) == 0 && D.ccfg_erases == 2);
    dev_m33();
    D.ccfg_fail = 2;
    CHECK(run("CC2674P10", false, false, 0, 4096, 0, &c) < 0 && strstr(c.err, "CCFG write"));
    // data in 0x50000800+: refused by the parser
    hex_n -= 13; // drop EOF
    hex_n += (size_t)snprintf(hex + hex_n, 64, ":0408000001020304EA\r\n:00000001FF\r\n");
    CHECK(run("CC2674P10", true, false, 0, 4096, 0, &c) < 0 && strstr(c.err, "beyond flash"));
    // class mix-ups: CC26x2 file on CC2674 and CC2674 file on CC2652P7, refused even with force
    img_new(352, 15, 1, 0);
    hex_make();
    CHECK(run("CC2674P10", true, true, 0, 4096, 0, &c) < 0 && strstr(c.err, "352K"));
    dev_m33();
    uint8_t live[0x800];
    memcpy(live, D.cf, sizeof(live));
    CHECK(run("CC2674P10", false, true, 0, 4096, 0, &c) < 0 && D.ccfg_erases == 0 && !memcmp(live, D.cf, 0x800));
    img_new(1024, 15, 1, 0);
    hex_make();
    CHECK(run("CC2652P7", true, true, 0, 4096, 0, &c) < 0 && strstr(c.err, "CC2674-1M"));
    // chip id must match: a CC26x2 BSL answering for a CC2674 entry is refused before any erase
    dev_m33();
    D.m33 = 0; // answers 3B30 (CC26x2)
    CHECK(run("CC2674P10", false, false, 0, 4096, 0, &c) < 0 && strstr(c.err, "chip id"));
}

static void test_m33_real(void) // real CC2674P10 images from the XZG-MT repository
{
    const char *dir = getenv("ZB_TI_FW_DIR");
    char d0[512];
    if (!dir) {
        snprintf(d0, sizeof(d0), "%s/xzg_development/zbfw/XZG-MT/ti", getenv("HOME") ? getenv("HOME") : ".");
        dir = d0;
    }
    static const char *f[] = {"coordinator/CC2674P10_coordinator_20261207.hex", "router/CC2674P10_router_20261207.hex",
                              "coordinator/znp_CC2674P10_E72_20261212.hex"};
    for (int i = 0; i < 3; i++) {
        char p[700];
        snprintf(p, sizeof(p), "%s/%s", dir, f[i]);
        if (hex_load(p) < 0) {
            printf("SKIP real file %s (set ZB_TI_FW_DIR)\n", p);
            continue;
        }
        zb_fw_check_t c;
        CHECK(run("CC2674P10", true, false, 0, 4096, 0, &c) == 0 && !strcmp(c.family, "CC2674-1M") &&
              c.bl_pin == 15 && c.bl_enabled);
        CHECK(img_cf[0x28] == 0xC5 && img_cf[0x29] == 0x0F && img_cf[0x2A] == 0xFE && img_cf[0x2B] == 0xC5);
        CHECK(run("CC2652P7", true, true, 0, 4096, 0, &c) < 0);
        run("CC2674P10", true, false, 0, 4096, 0, &c);
        uint32_t crc = c.crc32;
        dev_m33();
        memcpy(D.cf, img_cf, 0x7C); // live = what the factory image put there
        memcpy(D.cf + 0x18, (const uint8_t[]){1, 2, 3, 4, 5, 6, 7, 8}, 8);
        uint8_t live[0x800];
        memcpy(live, D.cf, sizeof(live));
        int r = run("CC2674P10", false, false, crc, 4096, 0, &c);
        if (r)
            printf("  %s err: %s\n", f[i], c.err);
        uint8_t want[0x800];
        memcpy(want, live, sizeof(want));
        memcpy(want, img_cf, 0x7C);
        memcpy(want + 0x18, live + 0x18, 8);
        CHECK(r == 0 && flash_eq_img() && !D.nacks && !D.bad_writes && D.ccfg_erases == 1 &&
              D.ccfg_first_op > D.main_crc_op && !memcmp(D.cf, want, 0x800));
    }
}

static int check_files(int argc, char **argv)
{
    static char buf[4096];
    for (int i = 2; i < argc; i++) {
        FILE *f = fopen(argv[i], "rb");
        zb_fw_check_t c;
        zb_flash_cfg_t cfg = {.dry_run = true, .kind = ZB_FW_KIND_TI_HEX, .bl_pin = -1, .bl_level = -1};
        zb_flash_t *j = zb_flash_begin(&cfg, &c);
        size_t n;
        while (f && (n = fread(buf, 1, sizeof(buf), f)) > 0 && zb_flash_feed(j, (uint8_t *)buf, n) == 0) {
        }
        zb_flash_end(j, false);
        if (f)
            fclose(f);
        const char *b = strrchr(argv[i], '/');
        printf("%s\t%s\tpin=%d\tlevel=%d\ten=%d\tlo=%X\thi=%X\terr=%s\twarn=%s\n", b ? b + 1 : argv[i],
               c.family[0] ? c.family : "-", c.bl_pin, c.bl_level, c.bl_enabled, c.lo, c.hi, c.err, c.warn);
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--check"))
        return check_files(argc, argv);
    test_valid(4096);
    test_valid(7);
    test_valid(1);
    test_refusals();
    test_crc_abort();
    test_cc2538();
    test_m33();
    test_m33_real();
    free(img), free(hex), free(D.fl);
    printf("test_flash_ti: %d passed, %d failed\n", passes, fails);
    return fails ? 1 : 0;
}
