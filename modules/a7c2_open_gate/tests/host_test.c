/* Host harness for pilot_a7c2_open_gate.c.
 *
 * The camera's CP memory, av-cam.bin and libmpr.so are replaced by plain
 * buffers built from the generated tables, so the module's full run (precheck,
 * five steps, the stored-record pointer chain, idempotence) can be exercised
 * on a PC before it is ever run on an A7 C II.
 *
 * Build and run: tests/run_host_test.sh
 */
#include "pilot.h"
#include "a7c2_open_gate_tables.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_REGIONS 640

struct region {
    uint32_t addr;
    uint32_t len;
    uint8_t *data;
};

static struct region g_regions[MAX_REGIONS];
static int g_region_count;

static uint8_t *g_avcam;
static uint32_t g_avcam_size;
static uint8_t *g_libmpr;
static uint32_t g_libmpr_size;
static int g_libmpr_present = 1;
static int g_cp_patch_present = 1;

static int g_cp_writes;
static int g_avcam_writes;
static int g_libmpr_writes;
static int g_failures;
static const char *g_config =
    "{\"mode\":\"4k\",\"family\":\"ntsc\",\"lcd\":true,\"settle_ms\":0,\"retries\":1,\"retry_ms\":1}";
static char g_state_written[256];

/* ------------------------------------------------------------ CP model */

static void regions_reset(void)
{
    int i;

    for (i = 0; i < g_region_count; i++)
        free(g_regions[i].data);
    g_region_count = 0;
}

static void region_new(uint32_t addr, uint32_t len, const uint8_t *init)
{
    struct region *r;

    if (g_region_count >= MAX_REGIONS) {
        fprintf(stderr, "host: too many regions\n");
        exit(2);
    }
    r = &g_regions[g_region_count++];
    r->addr = addr;
    r->len = len;
    r->data = calloc(1, len ? len : 1);
    if (!r->data) {
        fprintf(stderr, "host: out of memory\n");
        exit(2);
    }
    if (init)
        memcpy(r->data, init, len);
}

static struct region *region_find(uint32_t addr, uint32_t len, uint32_t *off)
{
    struct region *best = NULL;
    uint32_t best_len = 0;
    int i;

    for (i = 0; i < g_region_count; i++) {
        struct region *r = &g_regions[i];

        if (addr >= r->addr && (uint64_t)addr + len <= (uint64_t)r->addr + r->len) {
            if (!best || r->len < best_len) {
                best = r;
                best_len = r->len;
            }
        }
    }
    if (!best) {
        fprintf(stderr, "host: no CP region for 0x%08x+%u\n", addr, len);
        return NULL;
    }
    *off = addr - best->addr;
    return best;
}

static PilotStatus host_cp_read(uint64_t addr, void *out, size_t len)
{
    uint32_t off = 0;
    struct region *r;

    if (addr > UINT32_MAX || len == 0 || len > 4096)
        return PILOT_STATUS_INVALID_ARGUMENT;
    r = region_find((uint32_t)addr, (uint32_t)len, &off);
    if (!r)
        return PILOT_STATUS_RANGE;
    memcpy(out, r->data + off, len);
    return PILOT_STATUS_OK;
}

static PilotStatus cp_commit(uint64_t addr, const void *expected, const void *replacement, size_t len)
{
    uint32_t off = 0;
    struct region *r;

    if (addr > UINT32_MAX || len == 0 || len > 4096)
        return PILOT_STATUS_INVALID_ARGUMENT;
    r = region_find((uint32_t)addr, (uint32_t)len, &off);
    if (!r)
        return PILOT_STATUS_RANGE;
    if (expected && memcmp(r->data + off, expected, len) != 0)
        return PILOT_STATUS_CONFLICT;
    memcpy(r->data + off, replacement, len);
    g_cp_writes++;
    return PILOT_STATUS_OK;
}

static PilotStatus host_cp_write(uint64_t addr, const void *input, size_t len)
{
    return cp_commit(addr, NULL, input, len);
}

PilotStatus host_cp_patch(uint64_t addr, const void *expected,
                          const void *replacement, size_t len)
{
    return cp_commit(addr, expected, replacement, len);
}

/* --------------------------------------------------- av-cam / libmpr model */

static int host_avcam_range(uint32_t off, uint32_t len)
{
    return (uint64_t)off + len <= g_avcam_size;
}

int aog_host_avcam_open(void)
{
    return 0;
}

int aog_host_avcam_read(uint32_t off, void *out, uint32_t len)
{
    if (!g_avcam || !host_avcam_range(off, len))
        return -1;
    memcpy(out, g_avcam + off, len);
    return 0;
}

int aog_host_avcam_write(uint32_t off, const uint8_t *bytes, uint32_t len)
{
    if (!g_avcam || !host_avcam_range(off, len))
        return -1;
    memcpy(g_avcam + off, bytes, len);
    g_avcam_writes++;
    return 0;
}

uint64_t aog_host_libmpr_base(const char *soname)
{
    if (!g_libmpr_present)
        return 0;
    if (strcmp(soname, "libmpr.so") != 0)
        return 0;
    return (uint64_t)(uintptr_t)g_libmpr;
}

/* ------------------------------------------------------------- test data */

static void build_cp(const struct aog_state *st, uint32_t record_mode)
{
    uint32_t i;
    uint8_t imager[4];
    uint8_t ctrl[4];
    uint8_t obj[0x18];
    uint8_t ids[4];
    uint8_t record[0x170];
    const uint32_t ctrl_addr = 0x02000000u;
    const uint32_t obj_addr = 0x02000100u;
    const uint32_t ids_addr = 0x02000200u;
    const uint32_t rec_addr = 0x02001000u;

    regions_reset();

    if (g_cp_patch_present) {
        uint32_t w;

        for (w = 0; w < AOG_CP_WINDOW_COUNT; w++)
            region_new(aog_cp_windows[w].va, aog_cp_windows[w].len, aog_cp_windows[w].sig);
    }

    /* pointer chain: imager -> ctrl -> obj -> (count, ids, base) */
    imager[0] = (uint8_t)ctrl_addr;
    imager[1] = (uint8_t)(ctrl_addr >> 8);
    imager[2] = (uint8_t)(ctrl_addr >> 16);
    imager[3] = (uint8_t)(ctrl_addr >> 24);
    region_new(AOG_REC_IMAGER, 4, imager);
    ctrl[0] = (uint8_t)obj_addr;
    ctrl[1] = (uint8_t)(obj_addr >> 8);
    ctrl[2] = (uint8_t)(obj_addr >> 16);
    ctrl[3] = (uint8_t)(obj_addr >> 24);
    region_new(ctrl_addr + AOG_REC_CTRL_DRVPARAM, 4, ctrl);
    memset(obj, 0, sizeof(obj));
    obj[4] = 1; /* count */
    obj[8] = (uint8_t)ids_addr;
    obj[9] = (uint8_t)(ids_addr >> 8);
    obj[10] = (uint8_t)(ids_addr >> 16);
    obj[11] = (uint8_t)(ids_addr >> 24);
    obj[0x10] = (uint8_t)rec_addr;
    obj[0x11] = (uint8_t)(rec_addr >> 8);
    obj[0x12] = (uint8_t)(rec_addr >> 16);
    obj[0x13] = (uint8_t)(rec_addr >> 24);
    region_new(obj_addr, sizeof(obj), obj);
    ids[0] = (uint8_t)record_mode;
    ids[1] = (uint8_t)(record_mode >> 8);
    ids[2] = (uint8_t)(record_mode >> 16);
    ids[3] = (uint8_t)(record_mode >> 24);
    region_new(ids_addr, 4, ids);

    memset(record, 0, sizeof(record));
    for (i = 0; i < st->sensor->record->off_count; i++) {
        const uint16_t *offs = (const uint16_t *)(const void *)((const uint8_t *)aog_offs + st->sensor->record->offs_off);
        record[offs[i]] = aog_stock[st->sensor->record->stock_off + i];
    }
    region_new(rec_addr, sizeof(record), record);

    /* the design sites and guards, at their stock bytes */
    for (i = 0; i < st->dmm->site_count; i++)
        region_new(st->dmm->sites[i].addr, 4, aog_stock + st->dmm->sites[i].stock_off);
    for (i = 0; i < st->dmm->record_count; i++)
        region_new(st->dmm->records[i].addr, 20, st->dmm->records[i].file);
    for (i = 0; i < st->dmm->parent_count; i++)
        region_new(st->dmm->parents[i].addr, 20, st->dmm->parents[i].file);
    for (i = 0; i < st->sensor->site_count; i++) {
        const struct aog_patch *p = &st->sensor->sites[i];

        region_new(p->addr, p->len, aog_stock + p->stock_off);
    }
    for (i = 0; i < st->output->guard_count; i++)
        region_new(st->output->guards[i].addr, st->output->guards[i].len,
                   aog_patch + st->output->guards[i].bytes_off);
    for (i = 0; i < st->output->site_count; i++)
        region_new(st->output->sites[i].addr, 4, aog_stock + st->output->sites[i].stock_off);
    if (st->lcd) {
        for (i = 0; i < st->lcd->guard_count; i++)
            region_new(st->lcd->guards[i].addr, st->lcd->guards[i].len,
                       aog_patch + st->lcd->guards[i].bytes_off);
        for (i = 0; i < st->lcd->site_count; i++)
            region_new(st->lcd->sites[i].addr, 4, aog_stock + st->lcd->sites[i].stock_off);
    }
}

static uint32_t max_offset(const struct aog_enc *enc, int target)
{
    uint32_t max = 0;
    uint32_t i;

    for (i = 0; i < enc->site_count; i++) {
        const struct aog_patch *p = &enc->sites[i];

        if (p->target == target && p->addr + p->len > max)
            max = p->addr + p->len;
    }
    for (i = 0; i < enc->guard_count; i++) {
        const struct aog_guard *g = &enc->guards[i];

        if (g->target == target && g->addr + g->len > max)
            max = g->addr + g->len;
    }
    return max;
}

static void build_enc(const struct aog_enc *enc)
{
    uint32_t i;

    free(g_avcam);
    free(g_libmpr);
    g_avcam_size = max_offset(enc, AOG_TGT_AVCAM) + 0x1000;
    g_libmpr_size = max_offset(enc, AOG_TGT_LIBMPR) + 0x1000;
    g_avcam = calloc(1, g_avcam_size);
    g_libmpr = calloc(1, g_libmpr_size);
    if (!g_avcam || !g_libmpr) {
        fprintf(stderr, "host: out of memory\n");
        exit(2);
    }
    for (i = 0; i < enc->site_count; i++) {
        const struct aog_patch *p = &enc->sites[i];

        if (p->target == AOG_TGT_AVCAM)
            memcpy(g_avcam + p->addr, aog_stock + p->stock_off, p->len);
        else if (p->target == AOG_TGT_LIBMPR)
            memcpy(g_libmpr + p->addr, aog_stock + p->stock_off, p->len);
    }
    for (i = 0; i < enc->guard_count; i++) {
        const struct aog_guard *g = &enc->guards[i];

        if (g->target == AOG_TGT_AVCAM)
            memcpy(g_avcam + g->addr, aog_patch + g->bytes_off, g->len);
        else if (g->target == AOG_TGT_LIBMPR)
            memcpy(g_libmpr + g->addr, aog_patch + g->bytes_off, g->len);
    }
}

/* ---------------------------------------------------------------- checks */

static void fail(const char *fmt, ...)
{
    va_list ap;

    g_failures++;
    va_start(ap, fmt);
    fprintf(stderr, "FAIL ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

static int mem_is(int target, uint32_t addr, const uint8_t *bytes, uint32_t len)
{
    static uint8_t buf[4096];

    if (len > sizeof(buf))
        return 0;
    if (target == AOG_TGT_CP) {
        if (host_cp_read(addr, buf, len) != PILOT_STATUS_OK)
            return 0;
    } else if (target == AOG_TGT_AVCAM) {
        if (!g_avcam || !host_avcam_range(addr, len))
            return 0;
        memcpy(buf, g_avcam + addr, len);
    } else {
        if (!g_libmpr || (uint64_t)addr + len > g_libmpr_size)
            return 0;
        memcpy(buf, g_libmpr + addr, len);
    }
    return memcmp(buf, bytes, len) == 0;
}

static void check_patch_set(const struct aog_state *st, int expect_applied)
{
    uint32_t i;

    for (i = 0; i < st->dmm->site_count; i++) {
        const struct aog_dmm_word *w = &st->dmm->sites[i];

        if (!mem_is(AOG_TGT_CP, w->addr, aog_patch + w->patch_off, 4))
            fail("dmm word 0x%08x not patched", w->addr);
    }
    for (i = 0; i < st->sensor->site_count; i++) {
        const struct aog_patch *p = &st->sensor->sites[i];

        if (!mem_is(AOG_TGT_CP, p->addr, aog_patch + p->patch_off, p->len))
            fail("sensor site 0x%08x not patched", p->addr);
    }
    for (i = 0; i < st->sensor->record->off_count; i++) {
        const uint16_t *offs = (const uint16_t *)(const void *)((const uint8_t *)aog_offs + st->sensor->record->offs_off);
        uint8_t buf[1];

        if (host_cp_read(0x02001000u + offs[i], buf, 1) != PILOT_STATUS_OK ||
            buf[0] != aog_patch[st->sensor->record->patch_off + i])
            fail("stored record byte +0x%x not patched", offs[i]);
    }
    for (i = 0; i < st->output->site_count; i++) {
        const struct aog_patch *p = &st->output->sites[i];

        if (!mem_is(AOG_TGT_CP, p->addr, aog_patch + p->patch_off, p->len))
            fail("output site 0x%08x not patched", p->addr);
    }
    for (i = 0; i < st->encoder->site_count; i++) {
        const struct aog_patch *p = &st->encoder->sites[i];

        if (!mem_is(p->target, p->addr, aog_patch + p->patch_off, p->len))
            fail("encoder site %u:0x%x not patched", p->target, p->addr);
    }
    if (expect_applied && st->lcd) {
        for (i = 0; i < st->lcd->site_count; i++) {
            const struct aog_patch *p = &st->lcd->sites[i];

            if (!mem_is(AOG_TGT_CP, p->addr, aog_patch + p->patch_off, p->len))
                fail("lcd site 0x%08x not patched", p->addr);
        }
    }
}

static void check_stock(const struct aog_state *st)
{
    uint32_t i;

    for (i = 0; i < st->dmm->site_count; i++) {
        const struct aog_dmm_word *w = &st->dmm->sites[i];

        if (!mem_is(AOG_TGT_CP, w->addr, aog_stock + w->stock_off, 4))
            fail("dmm word 0x%08x changed", w->addr);
    }
    for (i = 0; i < st->sensor->site_count; i++) {
        const struct aog_patch *p = &st->sensor->sites[i];

        if (!mem_is(AOG_TGT_CP, p->addr, aog_stock + p->stock_off, p->len))
            fail("sensor site 0x%08x changed", p->addr);
    }
    for (i = 0; i < st->output->site_count; i++) {
        const struct aog_patch *p = &st->output->sites[i];

        if (!mem_is(AOG_TGT_CP, p->addr, aog_stock + p->stock_off, p->len))
            fail("output site 0x%08x changed", p->addr);
    }
    for (i = 0; i < st->encoder->site_count; i++) {
        const struct aog_patch *p = &st->encoder->sites[i];

        if (!mem_is(p->target, p->addr, aog_stock + p->stock_off, p->len))
            fail("encoder site %u:0x%x changed", p->target, p->addr);
    }
    for (i = 0; i < st->lcd->site_count; i++) {
        const struct aog_patch *p = &st->lcd->sites[i];

        if (!mem_is(AOG_TGT_CP, p->addr, aog_stock + p->stock_off, p->len))
            fail("lcd site 0x%08x changed", p->addr);
    }
}

/* ------------------------------------------------------------------ API */

static PilotStatus test_log_print(const char *message)
{
    printf("  [log] %s\n", message);
    return PILOT_STATUS_OK;
}

static PilotStatus test_mlog_print(const PilotModuleLogApi *log, const char *message)
{
    (void)log;
    (void)message;
    return PILOT_STATUS_OK;
}

static PilotStatus test_file_read(const PilotFileApi *file, const char *name, char *buffer, size_t cap)
{
    (void)file;
    (void)name;
    if (!cap)
        return PILOT_STATUS_INVALID_ARGUMENT;
    snprintf(buffer, cap, "%s", g_config);
    return PILOT_STATUS_OK;
}

static PilotStatus test_file_write(const PilotFileApi *file, const char *name, const char *text)
{
    (void)file;
    if (strcmp(name, "state.txt") == 0)
        snprintf(g_state_written, sizeof(g_state_written), "%s", text);
    return PILOT_STATUS_OK;
}

static PilotStatus test_time_utc(char *buffer, size_t cap)
{
    snprintf(buffer, cap, "host");
    return PILOT_STATUS_OK;
}

PilotStatus pilot_module_init(const PilotApi *api);

static const PilotFileApi g_file_api = {
    sizeof(PilotFileApi), NULL, test_file_read, test_file_write, NULL, NULL, NULL, NULL
};
static const PilotLogApi g_log_api = { test_log_print };
static const PilotModuleLogApi g_mlog_api = { NULL, test_mlog_print };
static const PilotCpMemApi g_cp_api = {
    sizeof(PilotCpMemApi), 0, host_cp_read, host_cp_write, host_cp_patch, NULL, NULL
};

static PilotApi make_api(void)
{
    PilotApi api;

    memset(&api, 0, sizeof(api));
    api.abi_version = PILOT_ABI_VERSION;
    api.struct_size = sizeof(PilotApi);
    api.feature_flags = PILOT_FEATURE_LOG | PILOT_FEATURE_CP_MEMORY;
    api.time_utc = test_time_utc;
    api.file = &g_file_api;
    api.log = &g_log_api;
    api.mlog = &g_mlog_api;
    api.cp_mem = &g_cp_api;
    api.version_string = "host";
    return api;
}

extern void aog_host_reset(void);

static void run_module(const struct aog_state *st, uint32_t record_mode)
{
    PilotApi api;

    build_cp(st, record_mode);
    build_enc(st->encoder);
    aog_host_reset();
    memset(g_state_written, 0, sizeof(g_state_written));
    api = make_api();
    (void)pilot_module_init(&api);
}

/* --------------------------------------------------------------- tests */

static void test_apply(const char *name, int mode, int family, const char *config, int lcd)
{
    const struct aog_state *st = &aog_states[mode][family];
    uint32_t mode_id = st->sensor->record->mode_id;

    printf("== %s\n", name);
    g_config = config;
    g_libmpr_present = 1;
    g_cp_writes = g_avcam_writes = g_libmpr_writes = 0;
    run_module(st, mode_id);
    printf("  writes: cp=%d avcam=%d libmpr=%d\n", g_cp_writes, g_avcam_writes, g_libmpr_writes);
    if (g_cp_writes == 0 || g_avcam_writes == 0)
        fail("%s: expected writes", name);
    check_patch_set(st, lcd);
    if (!lcd) {
        uint32_t i;

        for (i = 0; i < st->lcd->site_count; i++) {
            const struct aog_patch *p = &st->lcd->sites[i];

            if (!mem_is(AOG_TGT_CP, p->addr, aog_stock + p->stock_off, p->len))
                fail("%s: lcd site 0x%08x changed although lcd=false", name, p->addr);
        }
    }
    if (strlen(g_state_written) == 0 || !strstr(g_state_written, "result=applied"))
        fail("%s: state.txt not written as applied", name);
}

static void test_idempotent(const char *name, int mode, int family)
{
    const struct aog_state *st = &aog_states[mode][family];
    PilotApi api;

    printf("== %s\n", name);
    g_cp_writes = g_avcam_writes = g_libmpr_writes = 0;
    aog_host_reset();
    api = make_api();
    (void)pilot_module_init(&api);
    printf("  writes: cp=%d avcam=%d libmpr=%d\n", g_cp_writes, g_avcam_writes, g_libmpr_writes);
    if (g_cp_writes || g_avcam_writes || g_libmpr_writes)
        fail("%s: second run wrote again", name);
    check_patch_set(st, 1);
    if (!strstr(g_state_written, "result=applied"))
        fail("%s: state.txt not applied", name);
}

static void test_fail_closed(const char *name, int mode, int family, const char *config,
                             void (*tamper)(const struct aog_state *))
{
    const struct aog_state *st = &aog_states[mode][family];
    uint32_t mode_id = st->sensor->record->mode_id;

    printf("== %s\n", name);
    g_config = config;
    g_libmpr_present = 1;
    build_cp(st, mode_id);
    build_enc(st->encoder);
    if (tamper)
        tamper(st);
    aog_host_reset();
    memset(g_state_written, 0, sizeof(g_state_written));
    g_cp_writes = g_avcam_writes = g_libmpr_writes = 0;
    {
        PilotApi api = make_api();

        (void)pilot_module_init(&api);
    }
    printf("  writes: cp=%d avcam=%d libmpr=%d\n", g_cp_writes, g_avcam_writes, g_libmpr_writes);
    if (g_cp_writes || g_avcam_writes || g_libmpr_writes)
        fail("%s: wrote although the precheck should have stopped", name);
    if (!tamper)
        check_stock(st);
    if (!strstr(g_state_written, "result=failed"))
        fail("%s: state.txt not failed", name);
}

static void tamper_sensor(const struct aog_state *st)
{
    const struct aog_patch *p = &st->sensor->sites[0];
    uint32_t off = 0;
    struct region *r = region_find(p->addr, p->len, &off);

    if (r)
        r->data[off + 1] ^= 0x5a;
}

static void tamper_dmm_record(const struct aog_state *st)
{
    const struct aog_dmm_rec *rec = &st->dmm->records[0];
    uint32_t off = 0;
    struct region *r = region_find(rec->addr, 20, &off);

    if (r)
        r->data[off + 0] ^= 0x01;
}

static void tamper_encoder_guard(const struct aog_state *st)
{
    const struct aog_guard *g = NULL;
    uint32_t i;

    for (i = 0; i < st->encoder->guard_count; i++) {
        if (st->encoder->guards[i].target == AOG_TGT_AVCAM) {
            g = &st->encoder->guards[i];
            break;
        }
    }
    if (!g)
        return;
    g_avcam[g->addr] ^= 0x01;
}

static void test_auto(const char *name, int mode, const char *mode_text, int mem_family,
                      int expect_family)
{
    const struct aog_state *st = &aog_states[mode][mem_family];
    char config[160];

    printf("== %s\n", name);
    snprintf(config, sizeof(config),
             "{\"mode\":\"%s\",\"family\":\"auto\",\"settle_ms\":0,\"retries\":1,\"retry_ms\":1}",
             mode_text);
    g_config = config;
    g_libmpr_present = 1;
    g_cp_writes = g_avcam_writes = g_libmpr_writes = 0;
    run_module(st, st->sensor->record->mode_id);
    printf("  writes: cp=%d avcam=%d libmpr=%d\n", g_cp_writes, g_avcam_writes, g_libmpr_writes);
    if (g_cp_writes == 0 || g_avcam_writes == 0)
        fail("%s: expected writes", name);
    check_patch_set(st, 1);
    if (!strstr(g_state_written, expect_family ? "family=pal" : "family=ntsc"))
        fail("%s: detected family wrong: %s", name, g_state_written);
    if (!strstr(g_state_written, "result=applied"))
        fail("%s: state.txt not applied", name);
}

static void test_auto_ambiguous(void)
{
    const struct aog_state *st = &aog_states[0][0];

    printf("== family=auto with neither stock\n");
    g_config = "{\"mode\":\"4k\",\"family\":\"auto\",\"settle_ms\":0,\"retries\":1,\"retry_ms\":1}";
    g_libmpr_present = 1;
    build_cp(st, st->sensor->record->mode_id);
    build_enc(st->encoder);
    tamper_sensor(st);
    aog_host_reset();
    memset(g_state_written, 0, sizeof(g_state_written));
    g_cp_writes = g_avcam_writes = g_libmpr_writes = 0;
    {
        PilotApi api = make_api();

        (void)pilot_module_init(&api);
    }
    printf("  writes: cp=%d avcam=%d libmpr=%d\n", g_cp_writes, g_avcam_writes, g_libmpr_writes);
    if (g_cp_writes || g_avcam_writes || g_libmpr_writes)
        fail("ambiguous auto: wrote anyway");
    if (!strstr(g_state_written, "result=failed"))
        fail("ambiguous auto: state.txt not failed");
}

static void test_missing_cp_patch(void)
{
    const struct aog_state *st = &aog_states[0][0];

    printf("== CP UIPC patch missing stops before any write\n");
    g_config = "{\"mode\":\"4k\",\"family\":\"auto\",\"settle_ms\":0,\"retries\":1,\"retry_ms\":1}";
    g_libmpr_present = 1;
    g_cp_patch_present = 0;
    build_cp(st, st->sensor->record->mode_id);
    build_enc(st->encoder);
    aog_host_reset();
    memset(g_state_written, 0, sizeof(g_state_written));
    g_cp_writes = g_avcam_writes = g_libmpr_writes = 0;
    {
        PilotApi api = make_api();

        (void)pilot_module_init(&api);
    }
    g_cp_patch_present = 1;
    printf("  writes: cp=%d avcam=%d libmpr=%d\n", g_cp_writes, g_avcam_writes, g_libmpr_writes);
    if (g_cp_writes || g_avcam_writes || g_libmpr_writes)
        fail("missing CP patch: wrote anyway");
    if (!strstr(g_state_written, "result=failed"))
        fail("missing CP patch: state.txt not failed");
}

static void test_only_lcd(void)
{
    const struct aog_state *st = &aog_states[0][0];
    uint32_t i;

    printf("== only=lcd writes the rear-screen words and nothing else\n");
    g_config = "{\"mode\":\"4k\",\"family\":\"ntsc\",\"only\":\"lcd\",\"settle_ms\":0,\"retries\":1,\"retry_ms\":1}";
    g_libmpr_present = 1;
    g_cp_patch_present = 1;
    g_cp_writes = g_avcam_writes = g_libmpr_writes = 0;
    run_module(st, st->sensor->record->mode_id);
    printf("  writes: cp=%d avcam=%d libmpr=%d\n", g_cp_writes, g_avcam_writes, g_libmpr_writes);
    if (g_cp_writes == 0 || g_avcam_writes != 0)
        fail("only=lcd: unexpected writes");
    for (i = 0; i < st->lcd->site_count; i++) {
        const struct aog_patch *p = &st->lcd->sites[i];

        if (!mem_is(AOG_TGT_CP, p->addr, aog_patch + p->patch_off, p->len))
            fail("only=lcd: lcd site 0x%08x not patched", p->addr);
    }
    for (i = 0; i < st->sensor->site_count; i++) {
        const struct aog_patch *p = &st->sensor->sites[i];

        if (!mem_is(AOG_TGT_CP, p->addr, aog_stock + p->stock_off, p->len))
            fail("only=lcd: sensor site 0x%08x changed", p->addr);
    }
    if (!strstr(g_state_written, "result=applied"))
        fail("only=lcd: state.txt not applied");
}

static void test_only_none(void)
{
    const struct aog_state *st = &aog_states[0][0];

    printf("== only=none checks but writes nothing\n");
    g_config = "{\"mode\":\"4k\",\"family\":\"ntsc\",\"only\":\"none\",\"settle_ms\":0,\"retries\":1,\"retry_ms\":1}";
    g_libmpr_present = 1;
    g_cp_patch_present = 1;
    build_cp(st, st->sensor->record->mode_id);
    build_enc(st->encoder);
    aog_host_reset();
    memset(g_state_written, 0, sizeof(g_state_written));
    g_cp_writes = g_avcam_writes = g_libmpr_writes = 0;
    {
        PilotApi api = make_api();

        (void)pilot_module_init(&api);
    }
    printf("  writes: cp=%d avcam=%d libmpr=%d\n", g_cp_writes, g_avcam_writes, g_libmpr_writes);
    if (g_cp_writes || g_avcam_writes || g_libmpr_writes)
        fail("only=none: wrote anyway");
    check_stock(st);
    if (!strstr(g_state_written, "result=applied"))
        fail("only=none: state.txt not applied");
}

static void test_off(void)
{
    const struct aog_state *st = &aog_states[0][0];

    printf("== mode=off writes nothing\n");
    g_config = "{\"mode\":\"off\"}";
    g_libmpr_present = 1;
    build_cp(st, st->sensor->record->mode_id);
    build_enc(st->encoder);
    aog_host_reset();
    memset(g_state_written, 0, sizeof(g_state_written));
    g_cp_writes = g_avcam_writes = g_libmpr_writes = 0;
    {
        PilotApi api = make_api();

        (void)pilot_module_init(&api);
    }
    printf("  writes: cp=%d avcam=%d libmpr=%d\n", g_cp_writes, g_avcam_writes, g_libmpr_writes);
    if (g_cp_writes || g_avcam_writes || g_libmpr_writes)
        fail("mode=off wrote to the camera model");
    if (!strstr(g_state_written, "result=off"))
        fail("mode=off: state.txt not off");
}

static void test_missing_libmpr(void)
{
    const struct aog_state *st = &aog_states[0][0];

    printf("== libmpr.so missing stops before any write\n");
    g_config = "{\"mode\":\"4k\",\"family\":\"ntsc\",\"retries\":1,\"retry_ms\":1}";
    g_libmpr_present = 0;
    build_cp(st, st->sensor->record->mode_id);
    build_enc(st->encoder);
    aog_host_reset();
    memset(g_state_written, 0, sizeof(g_state_written));
    g_cp_writes = g_avcam_writes = g_libmpr_writes = 0;
    {
        PilotApi api = make_api();

        (void)pilot_module_init(&api);
    }
    printf("  writes: cp=%d avcam=%d libmpr=%d\n", g_cp_writes, g_avcam_writes, g_libmpr_writes);
    if (g_cp_writes || g_avcam_writes || g_libmpr_writes)
        fail("libmpr missing: wrote anyway");
    check_stock(st);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    const char *cfg4k =
        "{\"mode\":\"4k\",\"family\":\"ntsc\",\"lcd\":true,\"settle_ms\":0,\"retries\":1,\"retry_ms\":1}";
    const char *cfg4kpal =
        "{\"mode\":\"4k\",\"family\":\"pal\",\"lcd\":true,\"settle_ms\":0,\"retries\":1,\"retry_ms\":1}";
    const char *cfg57k =
        "{\"mode\":\"57k\",\"family\":\"ntsc\",\"lcd\":true,\"settle_ms\":0,\"retries\":1,\"retry_ms\":1}";
    const char *cfg57kpal =
        "{\"mode\":\"57k\",\"family\":\"pal\",\"lcd\":true,\"settle_ms\":0,\"retries\":1,\"retry_ms\":1}";
    const char *cfg4knolcd =
        "{\"mode\":\"4k\",\"family\":\"ntsc\",\"lcd\":false,\"settle_ms\":0,\"retries\":1,\"retry_ms\":1}";

    test_apply("4K NTSC", 0, 0, cfg4k, 1);
    test_idempotent("4K NTSC second run", 0, 0);
    test_apply("4K PAL", 0, 1, cfg4kpal, 1);
    test_apply("5.7K NTSC", 1, 0, cfg57k, 1);
    test_apply("5.7K PAL", 1, 1, cfg57kpal, 1);
    test_apply("4K NTSC without the rear-screen step", 0, 0, cfg4knolcd, 0);
    test_auto("4K NTSC memory, family=auto", 0, "4k", 0, 0);
    test_auto("4K PAL memory, family=auto", 0, "4k", 1, 1);
    test_auto("5.7K PAL memory, family=auto", 1, "57k", 1, 1);
    test_auto_ambiguous();
    test_missing_cp_patch();
    test_only_none();
    test_only_lcd();
    test_off();
    test_missing_libmpr();
    test_fail_closed("PAL config on NTSC memory (record mode differs)", 0, 0, cfg4kpal, NULL);
    test_fail_closed("tampered sensor stock byte", 0, 0, cfg4k, tamper_sensor);
    test_fail_closed("used DMM record (extra byte differs)", 0, 0, cfg4k, tamper_dmm_record);
    test_fail_closed("tampered av-cam guard", 0, 0, cfg4k, tamper_encoder_guard);

    if (g_failures) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("ALL HOST CHECKS PASSED\n");
    return 0;
}
