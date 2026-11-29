/* A7 C II 2.01 open gate (3840x2560 / 5760x3840) as a Pilot module.
 *
 * Port of the PC-side kit `a7cii-open-gate-test` (windows/tools/camera_tests/
 * CT6_memory_read_check): the same six steps, the same stock-byte checks, the
 * same order, applied from inside appFw instead of over USB in service mode.
 *
 *   step 1  DMM     dmmwb4688_c2_v1        the raw write buffer made taller
 *   step 2  sensor  ogsq / og57n (+0x170 stored record)  every sensor row
 *   step 3  output  outsz2560 / og57cp     the output size 3840x2560 / 5760x3840
 *   step 4  encoder ogfile2560_hs_s_c2_v2 / ogfile57r300m1_c2_v4
 *                                          av-cam.bin tables + libmpr.so rows,
 *                                          MP4 headers say the real size
 *   step 5  screen  lcdfill_c2_v2          rear screen at 3:2, focus frames
 *
 * The kit's step 6 (lcdcycle_c2_v1, the C2 preview cycle) is NOT included:
 * it rewrites the .rela.dyn cave of appFw.so and needs two call-site hooks;
 * that is a separate piece of work (see README).
 *
 * Everything is temporary: a cold boot (battery out for 10 seconds) reloads
 * the firmware images and the camera is stock again.  Nothing is written to
 * flash, no file is changed.
 *
 * Read `config.txt` in the module directory:
 *   { "mode": "4k" | "57k" | "off", "family": "ntsc" | "pal", "lcd": true,
 *     "settle_ms": 2000, "retries": 20, "retry_ms": 500 }
 */
#define _GNU_SOURCE
#include "pilot_mod_util.h"
#include "a7c2_open_gate_tables.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#ifdef AOG_HOST_TEST
/* Host harness (tests/host_test.c): plain memory instead of the camera. */
uint64_t aog_host_libmpr_base(const char *soname);
int aog_host_avcam_open(void);
int aog_host_avcam_read(uint32_t off, void *out, uint32_t len);
int aog_host_avcam_write(uint32_t off, const uint8_t *bytes, uint32_t len);
#endif

#define AOG_LOG_PREFIX "A7C2_OPEN_GATE"
#define AOG_CONFIG_NAME PILOT_MODULE_CONFIG_NAME
#define AOG_STATE_NAME "state.txt"
#define AOG_BUF_MAX 4096u

enum {
    AOG_MODE_OFF = 0,
    AOG_MODE_4K = 1,
    AOG_MODE_57K = 2,
};

struct aog_config {
    int mode;
    int family;      /* 0 = NTSC, 1 = PAL */
    int lcd;
    int settle_ms;
    int retries;
    int retry_ms;
};

struct aog_run {
    const PilotApi *api;
    struct aog_config cfg;
    int libmpr_found;
    uint64_t libmpr_base;
    int devmem_fd;
    char err[160];
    char step[32];
};

static uint8_t g_cp_buf[AOG_BUF_MAX];
static uint8_t g_avcam_buf[AOG_BUF_MAX];

/* ---------------------------------------------------------------- logging */

static void aog_log(struct aog_run *run, const char *fmt, ...)
{
    char line[320];
    va_list ap;

    if (!run || !run->api)
        return;
    va_start(ap, fmt);
    (void)vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    pm_emit_log(run->api, line);
}

static void aog_fail(struct aog_run *run, const char *fmt, ...)
{
    va_list ap;

    if (!run)
        return;
    va_start(ap, fmt);
    (void)vsnprintf(run->err, sizeof(run->err), fmt, ap);
    va_end(ap);
    aog_log(run, "%s %s FAILED: %s", AOG_LOG_PREFIX, run->step, run->err);
}

/* --------------------------------------------------------------- config */

static void cfg_defaults(struct aog_config *cfg)
{
    cfg->mode = AOG_MODE_4K;
    cfg->family = 0;
    cfg->lcd = 1;
    cfg->settle_ms = 2000;
    cfg->retries = 20;
    cfg->retry_ms = 500;
}

static const char *cfg_find(const char *text, const char *key)
{
    char needle[48];
    const char *at;

    (void)snprintf(needle, sizeof(needle), "\"%s\"", key);
    at = strstr(text, needle);
    if (!at)
        return NULL;
    at += strlen(needle);
    at = strchr(at, ':');
    return at ? at + 1 : NULL;
}

static int aog_atoi(const char *at, int fallback)
{
    int value = 0;
    int digits = 0;

    while (*at == ' ' || *at == '\t')
        at++;
    while (*at >= '0' && *at <= '9') {
        value = value * 10 + (*at - '0');
        at++;
        digits++;
        if (value > 600000)
            return fallback;
    }
    return digits ? value : fallback;
}

static int cfg_int(const char *text, const char *key, int fallback)
{
    const char *at = cfg_find(text, key);

    return at ? aog_atoi(at, fallback) : fallback;
}

static int cfg_bool(const char *text, const char *key, int fallback)
{
    const char *at = cfg_find(text, key);

    if (!at)
        return fallback;
    if (strncmp(at, "true", 4) == 0)
        return 1;
    if (strncmp(at, "false", 5) == 0)
        return 0;
    return cfg_int(text, key, fallback) != 0;
}

static void cfg_str(const char *text, const char *key, char *out, size_t cap, const char *fallback)
{
    const char *at = cfg_find(text, key);
    const char *start;
    const char *end;

    (void)snprintf(out, cap, "%s", fallback);
    if (!at || cap < 2)
        return;
    while (*at == ' ' || *at == '\t')
        at++;
    if (*at != '"')
        return;
    start = at + 1;
    end = strchr(start, '"');
    if (!end || (size_t)(end - start) >= cap)
        return;
    memcpy(out, start, (size_t)(end - start));
    out[end - start] = '\0';
}

static void cfg_load(struct aog_run *run)
{
    char text[1024];
    char mode[16];
    char family[16];
    PilotStatus rc;

    cfg_defaults(&run->cfg);
    memset(text, 0, sizeof(text));
    if (!run->api->file || !run->api->file->read) {
        aog_log(run, "%s config: file api missing, using defaults", AOG_LOG_PREFIX);
        return;
    }
    rc = run->api->file->read(run->api->file, AOG_CONFIG_NAME, text, sizeof(text) - 1);
    if (rc != PILOT_STATUS_OK) {
        aog_log(run, "%s config: %s not readable (rc=%d), using defaults", AOG_LOG_PREFIX,
                AOG_CONFIG_NAME, (int)rc);
        return;
    }
    cfg_str(text, "mode", mode, sizeof(mode), "4k");
    cfg_str(text, "family", family, sizeof(family), "ntsc");
    if (strcmp(mode, "off") == 0)
        run->cfg.mode = AOG_MODE_OFF;
    else if (strcmp(mode, "57k") == 0)
        run->cfg.mode = AOG_MODE_57K;
    else
        run->cfg.mode = AOG_MODE_4K;
    run->cfg.family = (strcmp(family, "pal") == 0) ? 1 : 0;
    run->cfg.lcd = cfg_bool(text, "lcd", 1);
    run->cfg.settle_ms = cfg_int(text, "settle_ms", 2000);
    run->cfg.retries = cfg_int(text, "retries", 20);
    run->cfg.retry_ms = cfg_int(text, "retry_ms", 500);
    aog_log(run, "%s config mode=%s family=%s lcd=%d settle_ms=%d retries=%d/%dms",
            AOG_LOG_PREFIX, mode, run->cfg.family ? "pal" : "ntsc", run->cfg.lcd,
            run->cfg.settle_ms, run->cfg.retries, run->cfg.retry_ms);
}

static void cfg_write_state(struct aog_run *run, const char *result)
{
    char text[256];
    char when[48];
    const char *mode = "off";
    const char *family = run->cfg.family ? "pal" : "ntsc";

    if (run->cfg.mode == AOG_MODE_4K)
        mode = "4k";
    else if (run->cfg.mode == AOG_MODE_57K)
        mode = "57k";
    memset(when, 0, sizeof(when));
    if (run->api->time_utc)
        (void)run->api->time_utc(when, sizeof(when));
    (void)snprintf(text, sizeof(text), "mode=%s\nfamily=%s\nlcd=%d\nresult=%s\nutc=%s\n",
                   mode, family, run->cfg.lcd, result, when);
    if (run->api->file && run->api->file->write)
        (void)run->api->file->write(run->api->file, AOG_STATE_NAME, text);
}

/* ------------------------------------------------------------ primitives */

/* Camera glibc is 2.25; the sysroot headers here are newer, so avoid the C23
 * strtol/sscanf entry points (__isoc23_*) that the newer headers emit. */
#ifndef AOG_HOST_TEST
static int hexval(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}
#endif

static uint64_t aog_so_base(const char *soname)
{
#ifdef AOG_HOST_TEST
    return aog_host_libmpr_base(soname);
#else
    FILE *maps;
    char line[512];
    uint64_t base = 0;

    maps = fopen("/proc/self/maps", "r");
    if (!maps)
        return 0;
    while (fgets(line, sizeof(line), maps)) {
        const char *p = line;
        uint64_t lo = 0;
        uint64_t off = 0;

        if (!strstr(line, soname))
            continue;
        while (*p && *p != '-') {
            int v = hexval(*p);
            if (v < 0)
                break;
            lo = (lo << 4) | (uint64_t)v;
            p++;
        }
        if (*p != '-')
            continue;
        p++;
        while (*p && *p != ' ')
            p++;
        while (*p == ' ')
            p++;
        if (*p != 'r')
            continue;
        while (*p && *p != ' ')
            p++;
        while (*p == ' ')
            p++;
        while (*p && *p != ' ') {
            int v = hexval(*p);
            if (v < 0)
                break;
            off = (off << 4) | (uint64_t)v;
            p++;
        }
        if (off == 0) {
            base = lo;
            break;
        }
    }
    fclose(maps);
    return base;
#endif
}

static int cp_read(struct aog_run *run, uint32_t addr, void *out, uint32_t len, const char *what)
{
    PilotStatus rc;

    if (!run->api->cp_mem || !run->api->cp_mem->read) {
        aog_fail(run, "cp_mem->read missing");
        return -1;
    }
    rc = run->api->cp_mem->read((uint64_t)addr, out, len);
    if (rc != PILOT_STATUS_OK) {
        aog_fail(run, "%s: CP read 0x%08x+%u rc=%d", what, addr, len, (int)rc);
        return -1;
    }
    return 0;
}

static int cp_patch(struct aog_run *run, uint32_t addr, const uint8_t *stock,
                    const uint8_t *patch, uint32_t len, const char *what)
{
    PilotStatus rc;

    if (!run->api->cp_mem || !run->api->cp_mem->patch) {
        aog_fail(run, "cp_mem->patch missing");
        return -1;
    }
    rc = run->api->cp_mem->patch((uint64_t)addr, stock, patch, len);
    if (rc != PILOT_STATUS_OK) {
        aog_fail(run, "%s: CP patch 0x%08x+%u rc=%d (stock/window?)", what, addr, len, (int)rc);
        return -1;
    }
    return 0;
}

static int libmpr_read(struct aog_run *run, uint32_t off, void *out, uint32_t len, const char *what)
{
    if (!run->libmpr_found) {
        aog_fail(run, "%s: libmpr.so is not mapped in this process", what);
        return -1;
    }
    memcpy(out, (const void *)(uintptr_t)(run->libmpr_base + off), len);
    return 0;
}

static int libmpr_write(struct aog_run *run, uint32_t off, const uint8_t *bytes, uint32_t len,
                        int code, const char *what)
{
    uintptr_t target = (uintptr_t)(run->libmpr_base + off);
    uintptr_t page = target & ~(PM_PAGE_SIZE - 1ULL);
    size_t span = (size_t)(((target - page) + len + PM_PAGE_SIZE - 1ULL) & ~(PM_PAGE_SIZE - 1ULL));
    int prot = PROT_READ | PROT_WRITE | (code ? PROT_EXEC : 0);

    if (!run->libmpr_found) {
        aog_fail(run, "%s: libmpr.so is not mapped in this process", what);
        return -1;
    }
#ifdef AOG_HOST_TEST
    (void)page;
    (void)span;
    (void)prot;
    (void)code;
    memcpy((void *)target, bytes, len);
    return memcmp((const void *)target, bytes, len) == 0 ? 0 : -1;
#else
    if (mprotect((void *)page, span, prot) != 0) {
        aog_fail(run, "%s: mprotect(libmpr) failed errno=%d", what, errno);
        return -1;
    }
    memcpy((void *)target, bytes, len);
    __builtin___clear_cache((char *)target, (char *)(target + len));
    (void)mprotect((void *)page, span, code ? (PROT_READ | PROT_EXEC) : PROT_READ);
    if (memcmp((const void *)target, bytes, len) != 0) {
        aog_fail(run, "%s: libmpr read-back mismatch at 0x%x", what, off);
        return -1;
    }
    return 0;
#endif
}

#ifndef AOG_HOST_TEST
static int avcam_open(struct aog_run *run)
{
    if (run->devmem_fd >= 0)
        return 0;
    run->devmem_fd = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
    if (run->devmem_fd < 0) {
        aog_fail(run, "open /dev/mem failed errno=%d", errno);
        return -1;
    }
    return 0;
}
#endif

static int avcam_read(struct aog_run *run, uint32_t off, void *out, uint32_t len, const char *what)
{
#ifdef AOG_HOST_TEST
    (void)run;
    (void)what;
    return aog_host_avcam_read(off, out, len);
#else
    uint64_t phys = AOG_AVCAM_PHYS + off;

    if (avcam_open(run))
        return -1;
    if (pread(run->devmem_fd, out, len, (off_t)phys) != (ssize_t)len) {
        aog_fail(run, "%s: pread av-cam.bin 0x%llx+%u failed errno=%d", what,
                 (unsigned long long)phys, len, errno);
        return -1;
    }
    return 0;
#endif
}

static int avcam_write(struct aog_run *run, uint32_t off, const uint8_t *bytes, uint32_t len,
                       const char *what)
{
#ifdef AOG_HOST_TEST
    (void)run;
    (void)what;
    return aog_host_avcam_write(off, bytes, len);
#else
    uint64_t phys = AOG_AVCAM_PHYS + off;
    uint64_t page = phys & ~(uint64_t)(PM_PAGE_SIZE - 1ULL);
    uint64_t lead = phys - page;
    size_t map_len = (size_t)(((lead + len) + PM_PAGE_SIZE - 1ULL) & ~(PM_PAGE_SIZE - 1ULL));
    void *map;
    uint8_t verify[64];

    if (avcam_open(run))
        return -1;
    map = mmap(NULL, map_len, PROT_READ | PROT_WRITE, MAP_SHARED, run->devmem_fd, (off_t)page);
    if (map == MAP_FAILED) {
        aog_fail(run, "%s: mmap av-cam.bin 0x%llx failed errno=%d", what,
                 (unsigned long long)phys, errno);
        return -1;
    }
    memcpy((uint8_t *)map + lead, bytes, len);
    pm_dcache_clean_inval((uint8_t *)map + lead, len);
    (void)munmap(map, map_len);
    if (pread(run->devmem_fd, verify, len, (off_t)phys) != (ssize_t)len ||
        memcmp(verify, bytes, len) != 0) {
        aog_fail(run, "%s: av-cam.bin read-back mismatch at 0x%x", what, off);
        return -1;
    }
    return 0;
#endif
}

/* ------------------------------------------------------------- patch sets */

/* Check (and in apply mode write) one site.  A site already holding the patch
 * bytes counts as skipped, as the kit's libraries do. */
static int patch_one(struct aog_run *run, const struct aog_patch *site, int dry,
                     uint32_t *applied, uint32_t *skipped)
{
    const uint8_t *stock = aog_stock + site->stock_off;
    const uint8_t *patch = aog_patch + site->patch_off;

    switch (site->target) {
    case AOG_TGT_CP:
        if (cp_read(run, site->addr, g_cp_buf, site->len, "site") != 0)
            return -1;
        if (memcmp(g_cp_buf, patch, site->len) == 0) {
            (*skipped)++;
            return 0;
        }
        if (memcmp(g_cp_buf, stock, site->len) != 0) {
            aog_fail(run, "CP site 0x%08x holds neither stock nor patch bytes", site->addr);
            return -1;
        }
        if (dry) {
            (*applied)++;
            return 0;
        }
        if (cp_patch(run, site->addr, stock, patch, site->len, "site") != 0)
            return -1;
        if (cp_read(run, site->addr, g_cp_buf, site->len, "read-back") != 0)
            return -1;
        if (memcmp(g_cp_buf, patch, site->len) != 0) {
            aog_fail(run, "CP site 0x%08x read back different from the patch", site->addr);
            return -1;
        }
        (*applied)++;
        return 0;

    case AOG_TGT_LIBMPR:
        if (libmpr_read(run, site->addr, g_cp_buf, site->len, "site") != 0)
            return -1;
        if (memcmp(g_cp_buf, patch, site->len) == 0) {
            (*skipped)++;
            return 0;
        }
        if (memcmp(g_cp_buf, stock, site->len) != 0) {
            aog_fail(run, "libmpr offset 0x%x holds neither stock nor patch bytes", site->addr);
            return -1;
        }
        if (dry) {
            (*applied)++;
            return 0;
        }
        if (libmpr_write(run, site->addr, patch, site->len, site->code, "site") != 0)
            return -1;
        (*applied)++;
        return 0;

    case AOG_TGT_AVCAM:
        if (avcam_read(run, site->addr, g_avcam_buf, site->len, "site") != 0)
            return -1;
        if (memcmp(g_avcam_buf, patch, site->len) == 0) {
            (*skipped)++;
            return 0;
        }
        if (memcmp(g_avcam_buf, stock, site->len) != 0) {
            aog_fail(run, "av-cam.bin offset 0x%x holds neither stock nor patch bytes", site->addr);
            return -1;
        }
        if (dry) {
            (*applied)++;
            return 0;
        }
        if (avcam_write(run, site->addr, patch, site->len, "site") != 0)
            return -1;
        (*applied)++;
        return 0;

    default:
        aog_fail(run, "site 0x%x has unknown target %u", site->addr, site->target);
        return -1;
    }
}

static int guard_one(struct aog_run *run, const struct aog_guard *guard, const char *what)
{
    const uint8_t *bytes = aog_patch + guard->bytes_off;

    switch (guard->target) {
    case AOG_TGT_CP:
        if (cp_read(run, guard->addr, g_cp_buf, guard->len, what) != 0)
            return -1;
        break;
    case AOG_TGT_LIBMPR:
        if (libmpr_read(run, guard->addr, g_cp_buf, guard->len, what) != 0)
            return -1;
        break;
    case AOG_TGT_AVCAM:
        if (avcam_read(run, guard->addr, g_avcam_buf, guard->len, what) != 0)
            return -1;
        memcpy(g_cp_buf, g_avcam_buf, guard->len);
        break;
    default:
        aog_fail(run, "guard 0x%x has unknown target %u", guard->addr, guard->target);
        return -1;
    }
    if (memcmp(g_cp_buf, bytes, guard->len) != 0) {
        aog_fail(run, "%s: guard 0x%x is not the A7 C II 2.01 stock bytes", what, guard->addr);
        return -1;
    }
    return 0;
}

static void restore_site(struct aog_run *run, const struct aog_patch *site)
{
    const uint8_t *stock = aog_stock + site->stock_off;
    const uint8_t *patch = aog_patch + site->patch_off;

    switch (site->target) {
    case AOG_TGT_CP:
        (void)cp_patch(run, site->addr, patch, stock, site->len, "rollback");
        break;
    case AOG_TGT_LIBMPR:
        (void)libmpr_write(run, site->addr, stock, site->len, site->code, "rollback");
        break;
    case AOG_TGT_AVCAM:
        (void)avcam_write(run, site->addr, stock, site->len, "rollback");
        break;
    default:
        break;
    }
}

/* Apply one group of sites.  If a site refuses, the sites this call already
 * changed are put back (the kit's libraries do the same); a step that fails
 * therefore leaves no half-written group behind. */
static int apply_sites(struct aog_run *run, const struct aog_patch *sites, uint32_t count,
                       int dry, uint32_t *applied, uint32_t *skipped)
{
    uint8_t written[320];
    uint32_t i;

    if (count > sizeof(written))
        return -1;
    memset(written, 0, sizeof(written));
    for (i = 0; i < count; i++) {
        uint32_t before = *applied;
        int rc = patch_one(run, &sites[i], dry, applied, skipped);

        if (rc != 0) {
            if (!dry) {
                uint32_t j;

                for (j = i; j-- > 0; ) {
                    if (written[j])
                        restore_site(run, &sites[j]);
                }
            }
            return -1;
        }
        written[i] = (uint8_t)(*applied != before);
    }
    return 0;
}

static int apply_guards(struct aog_run *run, const struct aog_guard *guards, uint32_t count,
                        const char *what)
{
    uint32_t i;

    for (i = 0; i < count; i++) {
        if (guard_one(run, &guards[i], what) != 0)
            return -1;
    }
    return 0;
}

/* ---------------------------------------------------------- stored record */

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int rec_find(struct aog_run *run, const struct aog_record *rec, uint32_t *addr_out)
{
    uint8_t word[4];
    uint8_t obj[0x18];
    uint8_t ids[64 * 4];
    uint32_t ctrl;
    uint32_t obj_ptr;
    uint32_t count;
    uint32_t ids_ptr;
    uint32_t base;
    uint32_t i;
    uint32_t found = UINT32_MAX;

    if (cp_read(run, AOG_REC_IMAGER, word, 4, "record: imager object") != 0)
        return -1;
    ctrl = le32(word);
    if (ctrl < 0x00108000u || ctrl >= 0x10000000u) {
        aog_fail(run, "record: imager object 0x%08x points nowhere (0x%08x)", AOG_REC_IMAGER, ctrl);
        return -1;
    }
    if (cp_read(run, ctrl + AOG_REC_CTRL_DRVPARAM, word, 4, "record: drive params") != 0)
        return -1;
    obj_ptr = le32(word);
    if (obj_ptr < 0x00108000u || obj_ptr >= 0x10000000u) {
        aog_fail(run, "record: drive-parameter object 0x%08x points nowhere (0x%08x)",
                 ctrl + AOG_REC_CTRL_DRVPARAM, obj_ptr);
        return -1;
    }
    if (cp_read(run, obj_ptr, obj, sizeof(obj), "record: record table") != 0)
        return -1;
    count = le32(obj + 4);
    ids_ptr = le32(obj + 8);
    base = le32(obj + 0x10);
    if (count == 0 || count > 64 || ids_ptr < 0x00108000u || ids_ptr >= 0x10000000u ||
        base < 0x00108000u || base >= 0x10000000u) {
        aog_fail(run, "record: table at 0x%08x is not the expected one (count=%u ids=0x%08x base=0x%08x)",
                 obj_ptr, count, ids_ptr, base);
        return -1;
    }
    if (cp_read(run, ids_ptr, ids, count * 4, "record: mode ids") != 0)
        return -1;
    for (i = 0; i < count; i++) {
        if (le32(ids + 4 * i) == rec->mode_id) {
            found = i;
            break;
        }
    }
    if (found == UINT32_MAX) {
        aog_fail(run, "record: mode 0x%x is not in the camera's table (NTSC/PAL mismatch?)",
                 rec->mode_id);
        return -1;
    }
    *addr_out = base + found * rec->rec_size;
    if (*addr_out < 0x00108000u || *addr_out + rec->rec_size > 0x10000000u) {
        aog_fail(run, "record: mode 0x%x record at 0x%08x is out of range",
                 rec->mode_id, *addr_out);
        return -1;
    }
    return 0;
}

/* Check the record's changed bytes, then (unless dry) write the 64-byte lines
 * they live in, as the kit's level 5 does. */
static int rec_apply(struct aog_run *run, const struct aog_record *rec, uint32_t addr,
                     int dry, uint32_t *applied, uint32_t *skipped)
{
    uint8_t rec_now[0x170];
    const uint16_t *offs = (const uint16_t *)(const void *)((const uint8_t *)aog_offs + rec->offs_off);
    const uint8_t *stock = aog_stock + rec->stock_off;
    const uint8_t *patch = aog_patch + rec->patch_off;
    struct {
        uint32_t start;
        uint32_t len;
        uint8_t before[64];
    } written[8];
    uint32_t nwritten = 0;
    uint32_t i;
    uint32_t todo = 0;
    uint32_t line;
    uint32_t first_line;
    uint32_t last_line;

    if (cp_read(run, addr, rec_now, sizeof(rec_now), "record: content") != 0)
        return -1;
    for (i = 0; i < rec->off_count; i++) {
        uint16_t off = offs[i];
        if (off >= sizeof(rec_now)) {
            aog_fail(run, "record: offset 0x%x outside the record", off);
            return -1;
        }
        if (rec_now[off] == patch[i])
            continue;
        if (rec_now[off] != stock[i]) {
            aog_fail(run, "record: mode 0x%x byte +0x%x holds 0x%02x, neither stock 0x%02x nor patch 0x%02x",
                     rec->mode_id, off, rec_now[off], stock[i], patch[i]);
            return -1;
        }
        todo++;
    }
    if (!todo) {
        (*skipped)++;
        return 0;
    }
    (*applied)++;
    if (dry)
        return 0;

    /* One write per 64-byte line the changed bytes live in; each line is read
     * first and kept, so a failure can put the earlier lines back. */
    first_line = addr & ~63u;
    last_line = (addr + rec->rec_size + 63u) & ~63u;
    for (line = first_line; line < last_line && nwritten < 8; line += 64u) {
        uint8_t buf[64];
        uint32_t start = (line < addr) ? addr : line;
        uint32_t end = (line + 64u > addr + rec->rec_size) ? (addr + rec->rec_size) : (line + 64u);
        uint32_t changed = 0;

        if (end <= start)
            continue;
        for (i = 0; i < rec->off_count; i++) {
            uint32_t at = addr + offs[i];
            if (at >= start && at < end && rec_now[offs[i]] != patch[i])
                changed++;
        }
        if (!changed)
            continue;
        if (cp_read(run, start, written[nwritten].before, end - start, "record: line") != 0)
            goto undo;
        written[nwritten].start = start;
        written[nwritten].len = end - start;
        memcpy(buf, written[nwritten].before, end - start);
        for (i = 0; i < rec->off_count; i++) {
            uint32_t at = addr + offs[i];
            if (at >= start && at < end)
                buf[at - start] = patch[i];
        }
        if (cp_patch(run, start, NULL, buf, end - start, "record: line") != 0)
            goto undo;
        nwritten++;
    }
    if (!nwritten) {
        aog_fail(run, "record: nothing was written");
        return -1;
    }
    return 0;
undo:
    while (nwritten > 0) {
        nwritten--;
        (void)cp_patch(run, written[nwritten].start, NULL, written[nwritten].before,
                       written[nwritten].len, "record: rollback");
    }
    return -1;
}

/* ---------------------------------------------------------------- DMM */

static const struct aog_dmm_word *dmm_site_at(const struct aog_dmm *dmm, uint32_t addr)
{
    uint32_t i;

    for (i = 0; i < dmm->site_count; i++) {
        if (dmm->sites[i].addr == addr)
            return &dmm->sites[i];
    }
    return NULL;
}

/* A record must still hold the file's bytes outside the word this design
 * changes, and stock or patch bytes inside it. */
static int dmm_record_check(struct aog_run *run, const struct aog_dmm *dmm,
                            const struct aog_dmm_rec *rec)
{
    uint8_t cur[20];
    const struct aog_dmm_word *word = NULL;
    uint32_t i;

    if (cp_read(run, rec->addr, cur, sizeof(cur), "dmm: record") != 0)
        return -1;
    if (rec->site_off >= 0)
        word = dmm_site_at(dmm, rec->addr + (uint32_t)rec->site_off);
    for (i = 0; i < sizeof(cur); i++) {
        int inside = rec->site_off >= 0 && i >= (uint32_t)rec->site_off &&
                     i < (uint32_t)rec->site_off + 4u;
        if (!inside) {
            if (cur[i] != rec->file[i]) {
                aog_fail(run, "dmm: record 0x%08x byte +0x%x is 0x%02x, file says 0x%02x",
                         rec->addr, i, cur[i], rec->file[i]);
                return -1;
            }
            continue;
        }
        if (!word) {
            aog_fail(run, "dmm: no site for record 0x%08x +0x%x", rec->addr, i);
            return -1;
        }
        if (cur[i] == aog_patch[word->patch_off + (i - (uint32_t)rec->site_off)] ||
            cur[i] == aog_stock[word->stock_off + (i - (uint32_t)rec->site_off)])
            continue;
        aog_fail(run, "dmm: record 0x%08x +0x%x is 0x%02x, neither stock nor patch",
                 rec->addr, i, cur[i]);
        return -1;
    }
    return 0;
}

static int dmm_parent_check(struct aog_run *run, const struct aog_dmm *dmm,
                            const struct aog_dmm_rec *parent)
{
    uint8_t cur[20];
    uint64_t need = (uint64_t)dmm->new_unit_size * dmm->fit_units;

    if (cp_read(run, parent->addr, cur, sizeof(cur), "dmm: parent") != 0)
        return -1;
    if (memcmp(cur, parent->file, sizeof(cur)) != 0) {
        aog_fail(run, "dmm: parent 0x%08x is not the 2.01 file's record", parent->addr);
        return -1;
    }
    if ((uint64_t)le32(parent->file + 12) < need) {
        aog_fail(run, "dmm: parent 0x%08x holds %u bytes, two units need %llu",
                 parent->addr, le32(parent->file + 12), (unsigned long long)need);
        return -1;
    }
    return 0;
}

static int dmm_run(struct aog_run *run, const struct aog_dmm *dmm, int dry,
                   uint32_t *applied, uint32_t *skipped)
{
    uint8_t cur[4];
    uint32_t i;
    uint32_t todo = 0;

    for (i = 0; i < dmm->record_count; i++) {
        if (dmm_record_check(run, dmm, &dmm->records[i]) != 0)
            return -1;
    }
    for (i = 0; i < dmm->parent_count; i++) {
        if (dmm_parent_check(run, dmm, &dmm->parents[i]) != 0)
            return -1;
    }
    for (i = 0; i < dmm->site_count; i++) {
        const struct aog_dmm_word *site = &dmm->sites[i];
        if (cp_read(run, site->addr, cur, 4, "dmm: word") != 0)
            return -1;
        if (memcmp(cur, aog_patch + site->patch_off, 4) == 0) {
            (*skipped)++;
            continue;
        }
        if (memcmp(cur, aog_stock + site->stock_off, 4) != 0) {
            aog_fail(run, "dmm: word 0x%08x holds neither stock nor patch bytes", site->addr);
            return -1;
        }
        todo++;
    }
    (*applied) += todo;
    if (dry || !todo)
        return 0;
    {
        uint8_t written[8];
        uint32_t done = 0;

        if (dmm->site_count > sizeof(written))
            return -1;
        memset(written, 0, sizeof(written));
        for (i = 0; i < dmm->site_count; i++) {
            const struct aog_dmm_word *site = &dmm->sites[i];

            if (cp_read(run, site->addr, cur, 4, "dmm: word") != 0)
                goto undo;
            if (memcmp(cur, aog_patch + site->patch_off, 4) == 0)
                continue;
            if (cp_patch(run, site->addr, aog_stock + site->stock_off,
                         aog_patch + site->patch_off, 4, "dmm: word") != 0)
                goto undo;
            written[i] = 1;
            if (cp_read(run, site->addr, cur, 4, "dmm: read-back") != 0)
                goto undo;
            if (memcmp(cur, aog_patch + site->patch_off, 4) != 0) {
                aog_fail(run, "dmm: word 0x%08x read back different", site->addr);
                goto undo;
            }
            done++;
        }
        return 0;
    undo:
        for (i = 0; i < dmm->site_count; i++) {
            if (written[i])
                (void)cp_patch(run, dmm->sites[i].addr,
                               aog_patch + dmm->sites[i].patch_off,
                               aog_stock + dmm->sites[i].stock_off, 4, "dmm: rollback");
        }
        (void)done;
        return -1;
    }
}

/* -------------------------------------------------------------- the run */

/* Wait for both channels the run needs: the CP (a pcidma read of the sensor
 * object) and libmpr.so mapped into this process.  On a boot where libmpr is
 * loaded late this gives it retries*retry_ms more time; if it never appears the
 * run stops before writing (see the README's unverified item 3). */
static int wait_ready(struct aog_run *run)
{
    uint8_t probe[4];
    int i;

    for (i = 0; i < run->cfg.retries; i++) {
        if (!run->libmpr_found) {
            run->libmpr_base = aog_so_base("libmpr.so");
            run->libmpr_found = run->libmpr_base != 0;
        }
        if (run->libmpr_found && run->api->cp_mem && run->api->cp_mem->read &&
            run->api->cp_mem->read(AOG_REC_IMAGER, probe, sizeof(probe)) == PILOT_STATUS_OK)
            return 0;
        pm_sleep_ms((uint32_t)run->cfg.retry_ms);
    }
    if (!run->libmpr_found)
        aog_fail(run, "libmpr.so is not mapped in this process after %d tries",
                 run->cfg.retries);
    else
        aog_fail(run, "CP memory did not answer at 0x%x after %d tries", AOG_REC_IMAGER,
                 run->cfg.retries);
    return -1;
}

static int run_state(struct aog_run *run, const struct aog_state *state)
{
    uint32_t a, s;

    aog_log(run, "%s state=%s", AOG_LOG_PREFIX, state->name);

    /* Everything is checked before the first byte is written: a PAL camera
     * with an NTSC config, a different firmware or a used DMM must stop here
     * with the memory untouched. */
    (void)snprintf(run->step, sizeof(run->step), "precheck");
    a = s = 0;
    if (dmm_run(run, state->dmm, 1, &a, &s) != 0)
        return -1;
    a = s = 0;
    if (apply_sites(run, state->sensor->sites, state->sensor->site_count, 1, &a, &s) != 0)
        return -1;
    a = s = 0;
    if (apply_guards(run, state->output->guards, state->output->guard_count, "output guard") != 0)
        return -1;
    if (apply_sites(run, state->output->sites, state->output->site_count, 1, &a, &s) != 0)
        return -1;
    a = s = 0;
    if (apply_guards(run, state->encoder->guards, state->encoder->guard_count, "encoder guard") != 0)
        return -1;
    if (apply_sites(run, state->encoder->sites, state->encoder->site_count, 1, &a, &s) != 0)
        return -1;
    if (run->cfg.lcd) {
        a = s = 0;
        if (apply_guards(run, state->lcd->guards, state->lcd->guard_count, "lcd guard") != 0)
            return -1;
        if (apply_sites(run, state->lcd->sites, state->lcd->site_count, 1, &a, &s) != 0)
            return -1;
    }
    {
        uint32_t rec_addr = 0;

        if (rec_find(run, state->sensor->record, &rec_addr) != 0)
            return -1;
        a = s = 0;
        if (rec_apply(run, state->sensor->record, rec_addr, 1, &a, &s) != 0)
            return -1;
    }
    aog_log(run, "%s precheck ok: stock bytes match, no write yet", AOG_LOG_PREFIX);

    (void)snprintf(run->step, sizeof(run->step), "step1/dmm");
    a = s = 0;
    if (dmm_run(run, state->dmm, 0, &a, &s) != 0)
        return -1;
    aog_log(run, "%s step=1 dmm applied=%u skipped=%u", AOG_LOG_PREFIX, a, s);

    (void)snprintf(run->step, sizeof(run->step), "step2/sensor");
    a = s = 0;
    if (apply_sites(run, state->sensor->sites, state->sensor->site_count, 0, &a, &s) != 0)
        return -1;
    {
        uint8_t record_now[0x170];
        uint32_t rec_addr = 0;

        if (rec_find(run, state->sensor->record, &rec_addr) != 0)
            return -1;
        if (cp_read(run, rec_addr, record_now, sizeof(record_now), "record: before step 2") != 0)
            return -1;
        if (rec_apply(run, state->sensor->record, rec_addr, 0, &a, &s) != 0)
            return -1;
    }
    aog_log(run, "%s step=2 sensor applied=%u skipped=%u (with stored record)", AOG_LOG_PREFIX, a, s);

    (void)snprintf(run->step, sizeof(run->step), "step3/output");
    a = s = 0;
    if (apply_guards(run, state->output->guards, state->output->guard_count, "output guard") != 0)
        return -1;
    if (apply_sites(run, state->output->sites, state->output->site_count, 0, &a, &s) != 0)
        return -1;
    aog_log(run, "%s step=3 output applied=%u skipped=%u", AOG_LOG_PREFIX, a, s);

    (void)snprintf(run->step, sizeof(run->step), "step4/encoder");
    a = s = 0;
    if (apply_guards(run, state->encoder->guards, state->encoder->guard_count, "encoder guard") != 0)
        return -1;
    if (apply_sites(run, state->encoder->sites, state->encoder->site_count, 0, &a, &s) != 0)
        return -1;
    aog_log(run, "%s step=4 encoder applied=%u skipped=%u", AOG_LOG_PREFIX, a, s);

    if (run->cfg.lcd) {
        (void)snprintf(run->step, sizeof(run->step), "step5/lcd");
        a = s = 0;
        if (apply_guards(run, state->lcd->guards, state->lcd->guard_count, "lcd guard") != 0)
            return -1;
        if (apply_sites(run, state->lcd->sites, state->lcd->site_count, 0, &a, &s) != 0)
            return -1;
        aog_log(run, "%s step=5 lcd applied=%u skipped=%u", AOG_LOG_PREFIX, a, s);
    } else {
        aog_log(run, "%s step=5 lcd skipped (lcd=false)", AOG_LOG_PREFIX);
    }
    return 0;
}

static void *aog_worker(void *arg)
{
    struct aog_run *run = (struct aog_run *)arg;

    pm_sleep_ms((uint32_t)run->cfg.settle_ms);
    cfg_load(run);

    (void)snprintf(run->step, sizeof(run->step), "start");
    if (run->cfg.mode == AOG_MODE_OFF) {
        aog_log(run, "%s mode=off: nothing is written", AOG_LOG_PREFIX);
        cfg_write_state(run, "off");
        return NULL;
    }
    aog_log(run, "%s start mode=%s family=%s lcd=%d libmpr=%s",
            AOG_LOG_PREFIX, run->cfg.mode == AOG_MODE_4K ? "4k" : "57k",
            run->cfg.family ? "pal" : "ntsc", run->cfg.lcd,
            run->libmpr_found ? "mapped" : "NOT mapped");

    if (wait_ready(run) != 0) {
        aog_log(run, "%s STOPPED before any write: %s", AOG_LOG_PREFIX, run->err);
        cfg_write_state(run, "failed");
        return NULL;
    }

    if (run_state(run, &aog_states[run->cfg.mode - 1][run->cfg.family]) != 0) {
        if (run->err[0] == '\0')
            (void)snprintf(run->err, sizeof(run->err), "unknown failure");
        aog_log(run, "%s STOPPED at %s: %s", AOG_LOG_PREFIX, run->step, run->err);
        aog_log(run, "%s steps already written stay in memory: do not record; a cold boot "
                     "(battery out for 10 s) restores the camera", AOG_LOG_PREFIX);
        cfg_write_state(run, "failed");
        return NULL;
    }
    aog_log(run, "%s ALL STEPS IN PLACE (%s, %s): record 4K 24p/25p, full frame. "
                 "A cold boot restores the camera.",
            AOG_LOG_PREFIX, run->cfg.mode == AOG_MODE_4K ? "3840x2560" : "5760x3840",
            run->cfg.family ? "PAL" : "NTSC");
    cfg_write_state(run, "applied");
    return NULL;
}

/* ------------------------------------------------------------- entry */

PILOT_DECLARE_MODULE_MODEL();

static struct aog_run g_run;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_started;

#ifdef AOG_HOST_TEST
void aog_host_reset(void)
{
    pthread_mutex_lock(&g_lock);
    g_started = 0;
    memset(&g_run, 0, sizeof(g_run));
    g_run.devmem_fd = -1;
    pthread_mutex_unlock(&g_lock);
}
#endif

__attribute__((visibility("default")))
PilotStatus pilot_module_init(const PilotApi *api)
{
#ifndef AOG_HOST_TEST
    pthread_t tid;
    int rc;
#endif

    if (!api || api->abi_version != PILOT_ABI_VERSION || api->struct_size < sizeof(PilotApi))
        return PILOT_STATUS_UNSUPPORTED;
    if (!(api->feature_flags & PILOT_FEATURE_LOG) || !api->log || !api->log->print)
        return PILOT_STATUS_DISABLED;

    pthread_mutex_lock(&g_lock);
    if (g_started) {
        pthread_mutex_unlock(&g_lock);
        return PILOT_STATUS_OK;
    }
    g_started = 1;
    memset(&g_run, 0, sizeof(g_run));
    g_run.api = api;
    g_run.devmem_fd = -1;
    pthread_mutex_unlock(&g_lock);

    /* Make sure /pilot/modules/pilot_a7c2_open_gate/ exists before the worker
     * reads config.txt and later writes state.txt. */
    if (api->get_module_dir) {
        char dir[192];

        (void)api->get_module_dir("pilot_a7c2_open_gate", dir, sizeof(dir));
    }

    pm_emit_log(api, AOG_LOG_PREFIX " module loaded; applying the open-gate state in a worker");
#ifdef AOG_HOST_TEST
    aog_worker(&g_run);
    return PILOT_STATUS_OK;
#else
    rc = pthread_create(&tid, NULL, aog_worker, &g_run);
    if (rc != 0) {
        pm_emit_log(api, AOG_LOG_PREFIX " worker thread failed");
        return PILOT_STATUS_SYSTEM;
    }
    (void)pthread_detach(tid);
    return PILOT_STATUS_OK;
#endif
}
