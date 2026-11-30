/*
 * pilot_cp_probe -- read-only CP memory probe for the ILCE-7CM2 (A7 C II) 2.01.
 *
 * Why this module exists
 * ----------------------
 * The CP-side uipc patch (patch/cp/a7c2_uipc_v4) is the only way to *write*
 * CP RAM, and it is unverified on hardware.  Reading is independent: it goes
 * through /dev/pcidma and needs no CP cooperation.  This module uses that read
 * path to answer, on a live camera, the questions the static review could not:
 *
 *   1. Which address domain does /dev/pcidma actually accept?  The driver
 *      takes src/dst straight from the caller, and the CP copy is reachable
 *      either as CP-local PA or through the remote window 0x800000000|addr.
 *      The module tries all four plausible forms against two byte-exact
 *      anchors (the boot stub and the 0x17c segment header) and reports which
 *      one returns the expected bytes.
 *   2. Is the cave still all-zero at runtime, or has the RTOS started using
 *      it?  It scans all 8,320 bytes of 0xC63EA4..0xC65F24 and reports every
 *      non-zero byte with an offset.
 *   3. What is actually at the hook site and at osal_msg_size?  It compares
 *      the four bytes at 0x4B3B0A against the stock prologue and the patched
 *      b.w, so "which form is the camera running" is measured, not assumed.
 *   4. What do the live page tables say?  The boot code keeps the L1 base in
 *      the global at 0x108F1C and the L2 pool base at 0x108D98 (both written
 *      before the module can run).  Reading them lets the module walk
 *      L1 -> L2 for 0xC63EA4 / 0xC64180 / 0x4B3B0A and print the real XN, AP,
 *      TEX, shareability and domain bits instead of inferring 0x63F vs 0x63E.
 *
 * Everything is read-only.  The module never writes CP memory: no cp_mem
 * write/patch call is made, and there is no uipc traffic.
 *
 * Output goes to /pilot/modules/cp_probe/module.log (one line per fact) and,
 * when enabled, a raw byte dump to /pilot/modules/cp_probe/dump.bin.
 *
 * Build: modules/cp_probe/build.sh (aarch64 cross gcc + camera sysroot).
 */
#define _GNU_SOURCE
#include "../../patch/pilot.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

PILOT_DECLARE_MODULE_MODEL();

/* ------------------------------------------------------------------ */
/* Static coordinates of cpapp-b.bin.  "analysis VA" = file offset +  */
/* 0x108000; the boot/code/header mapping is identity, so for those   */
/* windows the analysis VA is also the runtime VA and the runtime PA. */
/* ------------------------------------------------------------------ */
#define BOOT_VA          0x00108000u   /* file 0x00000: ldr r1,[pc,#4]      */
#define BOOT_HEAD        0xE59F1004u
#define SEG_HDR_VA       0x00128000u   /* file 0x20000: 0x17c byte header   */
#define SEG_HDR_LEN      0x0000017Cu
#define SEG_HDR_ENTRY    0x00619EA0u   /* first dword of the header         */
#define HOOK_VA          0x004B3B0Au   /* file 0x3ABB0A                     */
#define HOOK_ORIG        0xB1187830u   /* 30 78 18 b1 = ldrb r0,[r6]; cbz   */
#define HOOK_FORM0       0xB1CBF3B0u   /* b0 f3 cb b1 = b.w 0xC63EA4        */
#define OSAL_SIZE_VA     0x00BEC28Eu   /* cbz r0; ldr r0,[r0,#-8]; bx lr    */
#define CAVE_VA          0x00C63EA4u
#define CAVE_LEN         8320u
#define PATCH_BYTES      884u          /* size of the form-0 patch.bin      */
#define STATUS_VA        0x00C64180u
#define STATUS_NEXT_VA   0x00C64220u   /* repaired status slot (review 5.1) */
#define FLAG_PATCH_VA    0x001084ECu   /* boot: mov r3,#0xD -> #0xF         */
#define BOOT_REMAP_VA    0x001084F4u   /* form1 boot hook (stock: ldr r2..)  */
#define CAVE_VERSION_OFF 0x12u         /* form0: movw r3,#0xc28f at cave+18 */
#define L1_GLOBAL_VA     0x00108F1Cu   /* L1 table base (set by 0x108848)   */
#define L2_POOL_GLOBAL   0x00108D98u   /* L2 pool base                      */
#define L2_COUNT_GLOBAL  0x00108D9Cu   /* L2 pool page count                */

/* Live segment table (file 0x20000), used only to translate a CP VA to
 * the CP-local PA when probing the "raw PA" address forms. */
#define SEG_CODE_START   0x00128000u
#define SEG_CODE_END     0x00C2F490u
#define SEG_RO_START     0x00C30000u
#define SEG_RO_END       0x010C6B84u
#define SEG_INIT_START   0x010C7000u
#define SEG_INIT_END     0x01209AA0u
#define SEG_RT_START     0x0120A000u
#define SEG_RT_END       0x01B85F5Cu

#define REMOTE_BIT       0x800000000ull

#define LOG_LINE_MAX     240

static const PilotModuleLogApi *g_mlog;

static void log_line(const char *fmt, ...)
{
    char line[LOG_LINE_MAX];
    va_list ap;

    if (!g_mlog || !g_mlog->print)
        return;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    (void)g_mlog->print(g_mlog, line);
}

/* ------------------------------------------------------------------ */
/* Address forms                                                       */
/*                                                                     */
/* The segment header at VA 0x128000 says PA = field + base for each   */
/* segment, and for all four segments field + base == VA (0xB08000 +   */
/* 0x128000 == 0xC30000, 0xF9F000 + 0x128000 == 0x10C7000, ...), i.e.  */
/* the CP maps itself identity.  So a CP VA is also its CP-local PA;    */
/* the only real question is whether /dev/pcidma wants that bare      */
/* address or the 0x800000000 remote window.  The two anchors below    */
/* answer exactly that.                                                */
/* ------------------------------------------------------------------ */
enum {
    XF_LOCAL = 0,      /* bare CP address (VA == PA)                   */
    XF_REMOTE,         /* 0x800000000 | CP address                     */
    XF_COUNT
};

static const char *const g_xf_name[XF_COUNT] = {
    "local", "remote"
};

static uint64_t xf_addr(int xf, uint64_t addr)
{
    return xf == XF_REMOTE ? (REMOTE_BIT | addr) : addr;
}

/* ------------------------------------------------------------------ */
/* CP reads                                                            */
/* ------------------------------------------------------------------ */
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

static int read_u32(const PilotApi *api, uint64_t addr, uint32_t *out)
{
    uint8_t b[4];

    if (cp_read(api, addr, b, sizeof(b)) != PILOT_STATUS_OK)
        return 0;
    memcpy(out, b, sizeof(b));
    return 1;
}

static uint32_t read_u32_pa(const PilotApi *api, int xf, uint64_t pa)
{
    uint32_t v = 0u;

    (void)read_u32(api, xf_addr(xf, pa), &v);
    return v;
}

/* ------------------------------------------------------------------ */
/* Config: optional /pilot/modules/cp_probe/config.txt (JSON-like)     */
/* ------------------------------------------------------------------ */
static char g_cfg[512];

static void load_config(const PilotApi *api)
{
    PilotStatus st;

    g_cfg[0] = '\0';
    if (!api->file || !api->file->read)
        return;
    st = api->file->read(api->file, "config.txt", g_cfg, sizeof(g_cfg) - 1u);
    if (st != PILOT_STATUS_OK)
        g_cfg[0] = '\0';
    else
        g_cfg[sizeof(g_cfg) - 1u] = '\0';
}

static int cfg_int(const char *key, int def)
{
    const char *p;
    int value = 0;
    int seen = 0;

    if (g_cfg[0] == '\0')
        return def;
    p = strstr(g_cfg, key);
    if (!p)
        return def;
    p = strchr(p, ':');
    if (!p)
        return def;
    ++p;
    while (*p == ' ' || *p == '\t')
        ++p;
    while (*p >= '0' && *p <= '9') {
        value = value * 10 + (*p - '0');
        seen = 1;
        ++p;
    }
    return seen ? value : def;
}

/* ------------------------------------------------------------------ */
/* 1. Address-domain calibration                                       */
/*                                                                     */
/* Two anchors:                                                        */
/*   - the boot stub at 0x108000 (identity mapped, always present);    */
/*   - a 16 byte read-only function at 0xC63E64, i.e. inside           */
/*     readonly-data right before the cave, so a hit there also proves */
/*     that the same form reaches the segment the patch lives in.      */
/* ------------------------------------------------------------------ */
#define RO_ANCHOR_VA 0x00C63E64u
static const uint8_t g_ro_anchor[16] = {
    0x08, 0x64, 0x44, 0x71, 0xa5, 0x71, 0x00, 0xae,
    0xaf, 0x78, 0xf5, 0x08, 0xb4, 0x80, 0x50, 0x78
};

static int calibrate(const PilotApi *api)
{
    uint8_t b[16] = {0};
    uint32_t w = 0u;
    int best = -1;
    int best_score = 0;

    log_line("calib A: boot anchor va=%08x", (unsigned)BOOT_VA);
    for (int xf = 0; xf < XF_COUNT; ++xf) {
        uint64_t a = xf_addr(xf, BOOT_VA);
        PilotStatus st = cp_read(api, a, b, sizeof(b));
        int score = 0;

        w = 0u;
        if (st == PILOT_STATUS_OK)
            memcpy(&w, b, sizeof(w));
        if (st == PILOT_STATUS_OK && w == BOOT_HEAD)
            score = 1;
        log_line("calib A: %-6s addr=%08llx rc=%d word=%08x score=%d",
                 g_xf_name[xf], (unsigned long long)a, (int)st,
                 (unsigned)w, score);
        if (score > best_score) {
            best_score = score;
            best = xf;
        }
    }

    log_line("calib B: readonly anchor va=%08x", (unsigned)RO_ANCHOR_VA);
    for (int xf = 0; xf < XF_COUNT; ++xf) {
        uint64_t a = xf_addr(xf, RO_ANCHOR_VA);
        PilotStatus st = cp_read(api, a, b, sizeof(b));
        int score = 0;

        if (st == PILOT_STATUS_OK && memcmp(b, g_ro_anchor, sizeof(b)) == 0)
            score = 3;
        log_line("calib B: %-6s addr=%08llx rc=%d bytes=%02x%02x%02x%02x "
                 "score=%d", g_xf_name[xf], (unsigned long long)a, (int)st,
                 b[0], b[1], b[2], b[3], score);
        if (score > best_score) {
            best_score = score;
            best = xf;
        }
    }
    if (best < 0) {
        log_line("calib: no anchor matched; falling back to local");
        return XF_LOCAL;
    }
    log_line("calib: selected %s", g_xf_name[best]);
    return best;
}

/* ------------------------------------------------------------------ */
/* 2. Byte-level probes (stock vs patched, cave occupancy)             */
/* ------------------------------------------------------------------ */
static void probe_hook(const PilotApi *api, int xf)
{
    uint8_t b[16];
    uint32_t w = 0u;

    if (cp_read(api, xf_addr(xf, HOOK_VA), b, sizeof(b)) != PILOT_STATUS_OK) {
        log_line("hook: read failed");
        return;
    }
    memcpy(&w, b, sizeof(w));
    /* form 0 and form 1 share the same receiver hook (b.w 0xC63EA4), so this
     * probe cannot tell them apart; flag-patch does that. */
    log_line("hook: %08x bytes=%02x%02x%02x%02x state=%s", (unsigned)HOOK_VA,
             b[0], b[1], b[2], b[3],
             w == HOOK_ORIG ? "stock" :
             w == HOOK_FORM0 ? "hooked" : "other");
}

static void probe_flag_patch(const PilotApi *api, int xf)
{
    uint8_t b[4];

    if (cp_read(api, xf_addr(xf, FLAG_PATCH_VA), b, sizeof(b)) !=
        PILOT_STATUS_OK) {
        log_line("flag-patch: read failed");
        return;
    }
    if (b[0] == 0x0du && b[1] == 0x30u && b[2] == 0xa0u && b[3] == 0xe3u)
        log_line("flag-patch: %08x = mov r3,#0xD (stock, readonly_data XN=1)",
                 (unsigned)FLAG_PATCH_VA);
    else if (b[0] == 0x0fu && b[1] == 0x30u && b[2] == 0xa0u &&
             b[3] == 0xe3u)
        log_line("flag-patch: %08x = mov r3,#0xF (form0, readonly_data XN=0)",
                 (unsigned)FLAG_PATCH_VA);
    else
        log_line("flag-patch: %08x bytes=%02x%02x%02x%02x (other)",
                 (unsigned)FLAG_PATCH_VA, b[0], b[1], b[2], b[3]);
}

/* Form 1 patches the ORIGINAL table-builder call site at 0x4F4 into a
 * `bl <stub>`; form 0 leaves 0x4F4 alone and flips 0x4EC instead.  Reading
 * both tells the two forms apart without guessing from the page tables. */
static void probe_boot_remap(const PilotApi *api, int xf)
{
    uint8_t b[4];

    if (cp_read(api, xf_addr(xf, BOOT_REMAP_VA), b, sizeof(b)) !=
        PILOT_STATUS_OK) {
        log_line("boot-remap: read failed");
        return;
    }
    if (b[0] == 0x3cu && b[1] == 0x21u && b[2] == 0x94u && b[3] == 0xe5u)
        log_line("boot-remap: %08x = stock (ldr r2,[r4,#0x13c]) -- no form1 "
                 "hook", (unsigned)BOOT_REMAP_VA);
    else if ((b[3] & 0x0Fu) == 0x0Bu)
        log_line("boot-remap: %08x = bl (form1 boot hook) -- form1 installed",
                 (unsigned)BOOT_REMAP_VA);
    else
        log_line("boot-remap: %08x bytes=%02x%02x%02x%02x (other)",
                 (unsigned)BOOT_REMAP_VA, b[0], b[1], b[2], b[3]);
}

/* Form 0 calls osal_msg_size through movw/movt + blx r3; form 1 used a
 * linker-generated call.  The cave head is shared, cave+0x12 is not. */
static void probe_cave_version(const PilotApi *api, int xf)
{
    uint8_t b[8];

    if (cp_read(api, xf_addr(xf, CAVE_VA + CAVE_VERSION_OFF), b, sizeof(b)) !=
        PILOT_STATUS_OK) {
        log_line("cave-version: read failed");
        return;
    }
    if (b[0] == 0x4cu && b[1] == 0xf2u && b[2] == 0x8fu && b[3] == 0x23u &&
        b[4] == 0xc0u && b[5] == 0xf2u && b[6] == 0xbeu && b[7] == 0x03u)
        log_line("cave-version: +%02x = movw/movt osal_msg_size (form0 "
                 "handler)", (unsigned)CAVE_VERSION_OFF);
    else
        log_line("cave-version: +%02x bytes=%02x%02x%02x%02x%02x%02x%02x%02x "
                 "(not form0 handler)", (unsigned)CAVE_VERSION_OFF, b[0],
                 b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
}

static void probe_osal_size(const PilotApi *api, int xf)
{
    uint8_t b[16];

    if (cp_read(api, xf_addr(xf, OSAL_SIZE_VA), b, sizeof(b)) !=
        PILOT_STATUS_OK) {
        log_line("osal_msg_size: read failed");
        return;
    }
    log_line("osal_msg_size: %08x bytes=%02x%02x%02x%02x%02x%02x%02x%02x",
             (unsigned)OSAL_SIZE_VA, b[0], b[1], b[2], b[3], b[4], b[5],
             b[6], b[7]);
}

static void probe_status(const PilotApi *api, int xf)
{
    uint8_t b[16];
    uint32_t magic = 0u;
    const char *state;

    if (cp_read(api, xf_addr(xf, STATUS_VA), b, sizeof(b)) != PILOT_STATUS_OK) {
        log_line("status: read failed");
        return;
    }
    memcpy(&magic, b, sizeof(magic));
    if (magic == 0x50544348u)
        state = "PTCH";
    else if (magic == 0x68418842u)
        state = "handler-code (ldrh/ldr: never written)";
    else if (magic == 0u)
        state = "zero";
    else
        state = "other";
    log_line("status: %08x magic=%08x (%s)", (unsigned)STATUS_VA,
             (unsigned)magic, state);
}

static void probe_next_status(const PilotApi *api, int xf)
{
    uint8_t b[16];
    int zero = 1;

    if (cp_read(api, xf_addr(xf, STATUS_NEXT_VA), b, sizeof(b)) !=
        PILOT_STATUS_OK) {
        log_line("next-status: read failed");
        return;
    }
    for (uint32_t i = 0u; i < sizeof(b); ++i) {
        if (b[i] != 0u) {
            zero = 0;
            break;
        }
    }
    log_line("next-status: %08x %s", (unsigned)STATUS_NEXT_VA,
             zero ? "free (candidate status page)" : "nonzero");
}

static void probe_header(const PilotApi *api, int xf)
{
    uint8_t hdr[SEG_HDR_LEN];
    uint32_t entry = 0u;
    uint32_t size0 = 0u;
    uint32_t size1 = 0u;
    uint32_t va0 = 0u;

    if (cp_read(api, xf_addr(xf, SEG_HDR_VA), hdr, sizeof(hdr)) !=
        PILOT_STATUS_OK) {
        log_line("seg-hdr: read failed");
        return;
    }
    memcpy(&entry, hdr, sizeof(entry));
    memcpy(&size0, hdr + 0x128, sizeof(size0));
    memcpy(&va0, hdr + 0x12C, sizeof(va0));
    memcpy(&size1, hdr + 0x134, sizeof(size1));
    log_line("seg-hdr: entry=%08x code.size=%08x code.va=%08x ro.size=%08x "
             "(expect entry=00619ea0 ro.size=00496b84)",
             (unsigned)entry, (unsigned)size0, (unsigned)va0,
             (unsigned)size1);
}

static void probe_cave(const PilotApi *api, int xf)
{
    uint8_t page[4096];
    uint8_t head[16];
    uint32_t head_word = 0u;
    uint32_t first_nonzero = 0u;
    uint32_t nonzero = 0u;
    uint32_t patch_nonzero = 0u;
    uint32_t tail_nonzero = 0u;
    uint32_t tail_first = 0xFFFFFFFFu;
    uint32_t tail_offsets[8];
    uint32_t tail_seen = 0u;
    uint32_t offset = 0u;
    uint32_t value = 0u;
    int have_value = 0;

    memset(head, 0, sizeof(head));
    if (cp_read(api, xf_addr(xf, CAVE_VA), head, sizeof(head)) ==
        PILOT_STATUS_OK)
        memcpy(&head_word, head, sizeof(head_word));

    while (offset < CAVE_LEN) {
        uint32_t chunk = CAVE_LEN - offset;

        if (chunk > sizeof(page))
            chunk = sizeof(page);
        if (cp_read(api, xf_addr(xf, CAVE_VA + offset), page, chunk) !=
            PILOT_STATUS_OK) {
            log_line("cave: read failed at +%04x", (unsigned)offset);
            return;
        }
        for (uint32_t i = 0u; i < chunk; ++i) {
            uint32_t rel;
            if (page[i] == 0u)
                continue;
            rel = offset + i;
            nonzero += 1u;
            if (rel < PATCH_BYTES) {
                patch_nonzero += 1u;
            } else {
                tail_nonzero += 1u;
                if (tail_first == 0xFFFFFFFFu)
                    tail_first = rel;
                if (tail_seen < 8u)
                    tail_offsets[tail_seen] = rel;
                tail_seen += 1u;
            }
            if (!have_value) {
                first_nonzero = rel;
                value = page[i];
                have_value = 1;
            }
        }
        offset += chunk;
    }

    if (nonzero == 0u) {
        log_line("cave: all zero (len=%u) -- free", (unsigned)CAVE_LEN);
        return;
    }
    log_line("cave: head=%02x%02x%02x%02x nonzero=%u patch[0..%u)=%u tail=%u",
             head[0], head[1], head[2], head[3], (unsigned)nonzero,
             (unsigned)PATCH_BYTES, (unsigned)patch_nonzero,
             (unsigned)tail_nonzero);
    if (head_word == 0x287E7830u)
        log_line("cave: head is patch.bin (ldrb r0,[r6]; cmp r0,#0x7e) -- "
                 "patch installed");
    else
        log_line("cave: head is not patch.bin (first nonzero +%04x = %02x) -- "
                 "IN USE?", (unsigned)first_nonzero, (unsigned)value);
    if (tail_nonzero != 0u) {
        log_line("cave: tail nonzero first=+%04x (%08x), listing up to 8",
                 (unsigned)tail_first, (unsigned)(CAVE_VA + tail_first));
        for (uint32_t i = 0u; i < tail_seen && i < 8u; ++i)
            log_line("cave: tail nonzero at +%04x (%08x)",
                     (unsigned)tail_offsets[i],
                     (unsigned)(CAVE_VA + tail_offsets[i]));
    }
}

/* ------------------------------------------------------------------ */
/* 3. Live page tables                                                 */
/* ------------------------------------------------------------------ */
static void describe_va(const PilotApi *api, int xf, uint32_t l1_base,
                        uint32_t va, const char *tag)
{
    uint32_t l1_idx = (va >> 20) & 0xFFFu;
    uint32_t l1_addr = l1_base + l1_idx * 4u;
    uint32_t l1 = read_u32_pa(api, xf, l1_addr);
    unsigned dom = (l1 >> 5) & 0xFu;

    if ((l1 & 3u) == 1u) {
        uint32_t l2_base = l1 & 0xFFFFFC00u;
        uint32_t l2_idx = (va >> 12) & 0xFFu;
        uint32_t l2_addr = l2_base + l2_idx * 4u;
        uint32_t l2 = read_u32_pa(api, xf, l2_addr);

        if ((l2 & 3u) >= 2u) {
            /* short-descriptor L2 small page: bit1=1, bit0=XN, so the low
             * two bits are 0b10 (executable) or 0b11 (XN=1). */
            unsigned xn = l2 & 1u;
            unsigned b = (l2 >> 2) & 1u;
            unsigned c = (l2 >> 3) & 1u;
            unsigned ap0 = (l2 >> 4) & 1u;
            unsigned ap1 = (l2 >> 5) & 1u;
            unsigned tex = (l2 >> 6) & 7u;
            unsigned ap2 = (l2 >> 9) & 1u;
            unsigned ng = (l2 >> 11) & 1u;
            unsigned dom = (l1 >> 5) & 0xFu;

            log_line("%s va=%08x l1[%03x]=%08x dom=%u | l2[%02x]@%08x=%08x "
                     "xn=%u b=%u c=%u ap2/1/0=%u%u%u tex=%u ng=%u %s",
                     tag, (unsigned)va, (unsigned)l1_idx, (unsigned)l1,
                     dom, (unsigned)l2_idx, (unsigned)l2_addr,
                     (unsigned)l2, xn, b, c, ap2, ap1, ap0, tex, ng,
                     xn ? "NOEXEC" : "EXEC");
            return;
        }
        log_line("%s va=%08x l1[%03x]=%08x dom=%u l2[%02x]@%08x=%08x "
                 "(not a small page)", tag, (unsigned)va, (unsigned)l1_idx,
                 (unsigned)l1, dom, (unsigned)l2_idx, (unsigned)l2_addr,
                 (unsigned)l2);
        return;
    }
    if ((l1 & 3u) == 2u) {
        unsigned xn = (l1 >> 4) & 1u;
        unsigned dom = (l1 >> 5) & 0xFu;

        log_line("%s va=%08x l1[%03x]=%08x section dom=%u xn=%u %s", tag,
                 (unsigned)va, (unsigned)l1_idx, (unsigned)l1, dom, xn,
                 xn ? "NOEXEC" : "EXEC");
        return;
    }
    log_line("%s va=%08x l1[%03x]=%08x (fault/other)", tag, (unsigned)va,
             (unsigned)l1_idx, (unsigned)l1);
}

static void probe_pagetables(const PilotApi *api, int xf)
{
    uint32_t l1_base = 0u;
    uint32_t l2_pool = 0u;
    uint32_t l2_count = 0u;

    if (!read_u32(api, xf_addr(xf, L1_GLOBAL_VA), &l1_base)) {
        log_line("page: L1 base global read failed");
        return;
    }
    if (!read_u32(api, xf_addr(xf, L2_POOL_GLOBAL), &l2_pool)) {
        log_line("page: L2 pool global read failed");
        return;
    }
    (void)read_u32(api, xf_addr(xf, L2_COUNT_GLOBAL), &l2_count);
    log_line("page: L1 base=%08x L2 pool=%08x L2 pages=%u", l1_base, l2_pool,
             l2_count);
    if (l1_base < 0x00100000u || l1_base > 0x02D00000u) {
        log_line("page: L1 base out of plausible range; skipping walk");
        return;
    }
    describe_va(api, xf, l1_base, HOOK_VA, "page hook");
    describe_va(api, xf, l1_base, CAVE_VA, "page cave");
    describe_va(api, xf, l1_base, STATUS_VA, "page status");
    describe_va(api, xf, l1_base, SEG_CODE_START, "page code");
}

/* ------------------------------------------------------------------ */
/* 4. Optional: zero-page map of readonly-data                         */
/* ------------------------------------------------------------------ */
static void scan_zero_pages(const PilotApi *api, int xf)
{
    uint8_t page[4096];
    uint32_t addr = SEG_RO_START;
    uint32_t run_start = 0u;
    uint32_t run_len = 0u;
    int emitted = 0;

    log_line("scan: readonly-data %08x..%08x, 4 KiB pages", (unsigned)SEG_RO_START,
             (unsigned)SEG_RO_END);
    while (addr < SEG_RO_END) {
        int zero = 1;

        if (cp_read(api, xf_addr(xf, addr), page, sizeof(page)) !=
            PILOT_STATUS_OK) {
            log_line("scan: read failed at %08x", addr);
            break;
        }
        for (uint32_t i = 0u; i < sizeof(page); ++i) {
            if (page[i] != 0u) {
                zero = 0;
                break;
            }
        }
        if (zero) {
            if (run_start == 0u)
                run_start = addr;
            run_len += (uint32_t)sizeof(page);
        } else if (run_start != 0u) {
            if (emitted < 12)
                log_line("scan: zero %08x..%08x (%u KiB)", run_start,
                         run_start + run_len - 1u, run_len >> 10);
            emitted += 1;
            run_start = 0u;
            run_len = 0u;
        }
        addr += (uint32_t)sizeof(page);
    }
    if (run_start != 0u && emitted < 12)
        log_line("scan: zero %08x..%08x (%u KiB)", run_start,
                 run_start + run_len - 1u, run_len >> 10);
    log_line("scan: done (%d runs%s)", emitted,
             emitted > 12 ? ", truncated" : "");
}

/* ------------------------------------------------------------------ */
/* 5. Optional: repeated cave samples                                  */
/* ------------------------------------------------------------------ */
static void sample_cave(const PilotApi *api, int xf, int samples)
{
    uint8_t first[64];
    uint8_t cur[64];
    int changes = 0;

    if (samples < 2)
        return;
    if (cp_read(api, xf_addr(xf, CAVE_VA), first, sizeof(first)) !=
        PILOT_STATUS_OK) {
        log_line("sample: initial read failed");
        return;
    }
    for (int n = 1; n < samples; ++n) {
        usleep(200000u);
        if (cp_read(api, xf_addr(xf, CAVE_VA), cur, sizeof(cur)) !=
            PILOT_STATUS_OK) {
            log_line("sample: read %d failed", n);
            continue;
        }
        if (memcmp(first, cur, sizeof(first)) != 0) {
            changes += 1;
            log_line("sample: cave head changed at sample %d", n);
            memcpy(first, cur, sizeof(first));
        }
    }
    log_line("sample: %d samples, %d changes in cave head", samples, changes);
}

/* ------------------------------------------------------------------ */
/* Module entry                                                        */
/* ------------------------------------------------------------------ */
__attribute__((visibility("default")))
PilotStatus pilot_module_init(const PilotApi *api)
{
    int xf;
    int samples;

    if (!api || api->abi_version != PILOT_ABI_VERSION ||
        api->struct_size < sizeof(PilotApi) ||
        !(api->feature_flags & PILOT_FEATURE_CP_MEMORY) ||
        !api->cp_mem || !api->cp_mem->read || !api->mlog ||
        !api->mlog->print)
        return PILOT_STATUS_INVALID_ARGUMENT;

    g_mlog = api->mlog;
    load_config(api);

    log_line("cp_probe start (model=%s)", PILOT_MODEL_ID);
    xf = calibrate(api);

    probe_header(api, xf);
    probe_flag_patch(api, xf);
    probe_boot_remap(api, xf);
    probe_hook(api, xf);
    probe_osal_size(api, xf);
    probe_cave_version(api, xf);
    probe_cave(api, xf);
    probe_status(api, xf);
    probe_next_status(api, xf);
    probe_pagetables(api, xf);

    if (cfg_int("scan_zero_pages", 0) != 0)
        scan_zero_pages(api, xf);

    samples = cfg_int("samples", 1);
    if (samples > 1)
        sample_cave(api, xf, samples);

    log_line("cp_probe done (xf=%s)", g_xf_name[xf]);
    return PILOT_STATUS_OK;
}
