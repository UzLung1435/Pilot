/*
 * klogger -- continuous CP + AP log collector for ILCE-7CM2.
 *
 * CP side (one shot, the klog stops growing after boot):
 *   cp/cp_log.txt      filtered text from the 0x000E0000 GOLK buffer
 *   cp/cp_klog.bin     raw bytes [0xC, head)
 *
 * AP side (kept by a detached thread):
 *   ap/kmsg.txt        /dev/kmsg; the fd stays open so each read returns only
 *                      new records after the initial drain (true increment)
 *   ap/files/NAME.dat  /log/AccessLog.{dat,bak}, /tmp/kikilog.dat, /tmp/log,
 *                      re-copied only when their size changes
 *
 * /pilot/modules/klogger/config.txt decides which sources are active:
 *
 *   {"cp_klog":true,"ap_kmsg":true,"ap_files":true,
 *    "interval_ms":2000,"kmsg_max":4194304,"file_max":2097152}
 *
 * Read-only: no CP writes, no changes to /log or /tmp.
 */
#define _GNU_SOURCE
#include "../../patch/pilot.h"

#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

PILOT_DECLARE_MODULE_MODEL();

#define MODULE_DIR    "/pilot/modules/klogger"
#define CONFIG_PATH   MODULE_DIR "/config.txt"
#define CP_DIR        MODULE_DIR "/cp"
#define AP_DIR        MODULE_DIR "/ap"
#define AP_FILES_DIR  MODULE_DIR "/ap/files"

#define KLOG_ADDR     0x000E0000u
#define KLOG_MAGIC    0x4B4C4F47u   /* 'GOLK' */
#define KLOG_HDR      0x000Cu
#define KLOG_SIZE     0x20000u      /* tomco.txt klog_size */
#define KLOG_DATA_MAX (KLOG_SIZE - KLOG_HDR)

typedef struct {
    int cp_klog;
    int ap_kmsg;
    int ap_files;
    int interval_ms;
    uint32_t kmsg_max;
    uint32_t file_max;
} klogger_cfg;

static const PilotModuleLogApi *g_mlog;
static klogger_cfg g_cfg;
static uint8_t g_klog[KLOG_SIZE];

static void log_line(const char *fmt, ...)
{
    char line[220];
    va_list ap;

    if (!g_mlog || !g_mlog->print)
        return;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    (void)g_mlog->print(g_mlog, line);
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static PilotStatus cp_read(const PilotApi *api, uint64_t addr, void *buf,
                           size_t len)
{
    uint8_t *p = (uint8_t *)buf;

    while (len > 0u) {
        size_t chunk = len > PILOT_CP_MEM_TRANSFER_MAX
                           ? PILOT_CP_MEM_TRANSFER_MAX
                           : len;
        PilotStatus st = api->cp_mem->read(addr, p, chunk);

        if (st != PILOT_STATUS_OK)
            return st;
        addr += chunk;
        p += chunk;
        len -= chunk;
    }
    return PILOT_STATUS_OK;
}

static void filter_text(uint8_t *buf, uint32_t len)
{
    uint32_t i;

    for (i = 0u; i < len; ++i) {
        uint8_t c = buf[i];
        if (c == '\n' || c == '\r' || c == '\t')
            continue;
        if (c >= 0x20u && c < 0x7fu)
            continue;
        buf[i] = '.';
    }
}

static void ensure_dirs(void)
{
    (void)mkdir(MODULE_DIR, 0755);
    (void)mkdir(CP_DIR, 0755);
    (void)mkdir(AP_DIR, 0755);
    (void)mkdir(AP_FILES_DIR, 0755);
}

/* ---- config ----------------------------------------------------------- */

static const char *json_value(const char *json, const char *key)
{
    const char *p = strstr(json, key);

    if (!p)
        return NULL;
    p = strchr(p + strlen(key), ':');
    if (!p)
        return NULL;
    ++p;
    while (*p == ' ' || *p == '\t')
        ++p;
    return p;
}

static int json_bool(const char *json, const char *key, int def)
{
    const char *p = json_value(json, key);

    if (!p)
        return def;
    if (strncmp(p, "true", 4) == 0)
        return 1;
    if (strncmp(p, "false", 5) == 0)
        return 0;
    return def;
}

static int json_int(const char *json, const char *key, int def)
{
    const char *p = json_value(json, key);

    if (!p)
        return def;
    return (int)strtol(p, NULL, 0);
}

static void load_config(klogger_cfg *c)
{
    FILE *f;
    char buf[1024];
    size_t n;

    c->cp_klog = 1;
    c->ap_kmsg = 1;
    c->ap_files = 1;
    c->interval_ms = 2000;
    c->kmsg_max = 4u * 1024u * 1024u;
    c->file_max = 2u * 1024u * 1024u;

    f = fopen(CONFIG_PATH, "r");
    if (!f) {
        log_line("config: %s absent, using defaults", CONFIG_PATH);
        return;
    }
    n = fread(buf, 1u, sizeof(buf) - 1u, f);
    fclose(f);
    buf[n] = '\0';

    c->cp_klog = json_bool(buf, "\"cp_klog\"", c->cp_klog);
    c->ap_kmsg = json_bool(buf, "\"ap_kmsg\"", c->ap_kmsg);
    c->ap_files = json_bool(buf, "\"ap_files\"", c->ap_files);
    c->interval_ms = json_int(buf, "\"interval_ms\"", c->interval_ms);
    c->kmsg_max = (uint32_t)json_int(buf, "\"kmsg_max\"", (int)c->kmsg_max);
    c->file_max = (uint32_t)json_int(buf, "\"file_max\"", (int)c->file_max);
    if (c->interval_ms < 100)
        c->interval_ms = 100;
    log_line("config: cp_klog=%d ap_kmsg=%d ap_files=%d interval=%dms",
             c->cp_klog, c->ap_kmsg, c->ap_files, c->interval_ms);
}

/* ---- CP klog ---------------------------------------------------------- */

static void dump_cp_klog(const PilotApi *api)
{
    uint8_t hdr[16];
    uint32_t magic, head, len, i;
    int lines = 0;
    FILE *f;

    if (!api->cp_mem || !api->cp_mem->read) {
        log_line("cp: no cp_mem read");
        return;
    }
    if (cp_read(api, KLOG_ADDR, hdr, sizeof(hdr)) != PILOT_STATUS_OK) {
        log_line("cp: klog header read failed");
        return;
    }
    magic = le32(hdr);
    head = le32(hdr + 4);
    if (magic != KLOG_MAGIC) {
        log_line("cp: klog magic %08x != GOLK", magic);
        return;
    }
    log_line("cp: klog head=%u", head);
    if (head <= KLOG_HDR) {
        log_line("cp: klog empty");
        return;
    }
    len = head - KLOG_HDR;
    if (len > KLOG_DATA_MAX) {
        len = KLOG_DATA_MAX;
        log_line("cp: head beyond klog_size, clamped");
    }
    if (cp_read(api, KLOG_ADDR + KLOG_HDR, g_klog, len) != PILOT_STATUS_OK) {
        log_line("cp: klog data read failed");
        return;
    }

    f = fopen(CP_DIR "/cp_klog.bin", "wb");
    if (f) {
        (void)fwrite(g_klog, 1u, len, f);
        fclose(f);
    }
    for (i = 0u; i < len; ++i) {
        if (g_klog[i] == '\n')
            lines += 1;
    }
    filter_text(g_klog, len);
    f = fopen(CP_DIR "/cp_log.txt", "wb");
    if (f) {
        (void)fwrite(g_klog, 1u, len, f);
        fclose(f);
        log_line("cp: %u bytes, %d lines -> cp/cp_log.txt", (unsigned)len,
                 lines + 1);
    } else {
        log_line("cp: cp/cp_log.txt open failed");
    }
}

/* ---- AP files --------------------------------------------------------- */

static off_t file_size(const char *path)
{
    int fd = open(path, O_RDONLY);
    off_t sz;

    if (fd < 0)
        return (off_t)-1;
    sz = lseek(fd, 0, SEEK_END);
    close(fd);
    return sz;
}

static void copy_file(const char *src, const char *dst, uint32_t cap)
{
    static uint8_t buf[4096];
    FILE *in = fopen(src, "rb");
    FILE *out;
    uint32_t total = 0u;
    size_t n;

    if (!in)
        return;
    out = fopen(dst, "wb");
    if (!out) {
        fclose(in);
        log_line("ap: %s open failed", dst);
        return;
    }
    while (total < cap) {
        size_t want = sizeof(buf);
        if (want > cap - total)
            want = cap - total;
        n = fread(buf, 1u, want, in);
        if (n == 0)
            break;
        if (fwrite(buf, 1u, n, out) != n)
            break;
        total += (uint32_t)n;
    }
    fclose(in);
    fclose(out);
    log_line("ap: %s -> %s (%u bytes)", src, dst, total);
}

static void *ap_worker(void *arg)
{
    klogger_cfg *cfg = (klogger_cfg *)arg;
    static char kmsg_buf[65536];
    int kmsg_fd = -1;
    FILE *kmsg_fp = NULL;
    uint32_t kmsg_written = 0;
    struct ap_file {
        const char *src;
        const char *dst;
        off_t last;
        int seen;
    } files[] = {
        {"/log/AccessLog.dat", AP_FILES_DIR "/AccessLog.dat", 0, 0},
        {"/log/AccessLog.bak", AP_FILES_DIR "/AccessLog.bak", 0, 0},
        {"/tmp/kikilog.dat", AP_FILES_DIR "/kikilog.dat", 0, 0},
        {"/tmp/log", AP_FILES_DIR "/tmp_log.txt", 0, 0},
    };
    size_t nf = sizeof(files) / sizeof(files[0]);
    size_t i;

    if (cfg->ap_kmsg) {
        kmsg_fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
        if (kmsg_fd >= 0) {
            kmsg_fp = fopen(AP_DIR "/kmsg.txt", "a");
            if (!kmsg_fp)
                log_line("ap: kmsg.txt open failed");
        } else {
            log_line("ap: /dev/kmsg not openable");
        }
    }
    log_line("ap: worker started (kmsg=%d files=%d)", cfg->ap_kmsg,
             cfg->ap_files);

    for (;;) {
        if (cfg->ap_kmsg && kmsg_fd >= 0 && kmsg_fp) {
            ssize_t n;
            while ((n = read(kmsg_fd, kmsg_buf, sizeof(kmsg_buf))) > 0) {
                if (kmsg_written + (uint32_t)n > cfg->kmsg_max) {
                    fclose(kmsg_fp);
                    kmsg_fp = NULL;
                    log_line("ap: kmsg.txt reached %u bytes, stop",
                             cfg->kmsg_max);
                    break;
                }
                (void)fwrite(kmsg_buf, 1u, (size_t)n, kmsg_fp);
                kmsg_written += (uint32_t)n;
            }
            if (kmsg_fp)
                (void)fflush(kmsg_fp);
        }
        if (cfg->ap_files) {
            for (i = 0u; i < nf; ++i) {
                off_t sz = file_size(files[i].src);
                if (sz < 0)
                    continue;
                if (files[i].seen && sz == files[i].last)
                    continue;
                copy_file(files[i].src, files[i].dst, cfg->file_max);
                files[i].last = sz;
                files[i].seen = 1;
            }
        }
        usleep((useconds_t)cfg->interval_ms * 1000u);
    }
    return NULL;
}

__attribute__((visibility("default")))
PilotStatus pilot_module_init(const PilotApi *api)
{
    pthread_t tid;
    pthread_attr_t attr;

    if (!api || api->abi_version != PILOT_ABI_VERSION ||
        api->struct_size < sizeof(PilotApi) ||
        !api->mlog || !api->mlog->print)
        return PILOT_STATUS_INVALID_ARGUMENT;

    g_mlog = api->mlog;
    log_line("klogger start");
    ensure_dirs();
    load_config(&g_cfg);

    if (g_cfg.cp_klog && api->cp_mem && api->cp_mem->read)
        dump_cp_klog(api);
    else
        log_line("cp: klog disabled");

    if (g_cfg.ap_kmsg || g_cfg.ap_files) {
        (void)pthread_attr_init(&attr);
        (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        (void)pthread_attr_setstacksize(&attr, 512u * 1024u);
        if (pthread_create(&tid, &attr, ap_worker, &g_cfg) != 0)
            log_line("ap: worker create failed");
        (void)pthread_attr_destroy(&attr);
    } else {
        log_line("ap: all sources disabled");
    }

    log_line("klogger done (worker %s)", (g_cfg.ap_kmsg || g_cfg.ap_files)
                                             ? "running" : "not started");
    return PILOT_STATUS_OK;
}
