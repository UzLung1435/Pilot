/* Minimal validation: take over a native C2 setting page (File Format) the
 * same way opengate's video_menu_runtime.c does, and let the firmware render
 * it natively.  This deliberately avoids any自建 screen / render-chain hook.
 *
 * Goal of this revision: prove that a runtime-dlopen'd Pilot DSO can make a
 * native setting page show our own labels.  Rows 130/131/132 become
 * "Pilot Test A/B/C"; selecting one is accepted by our getter/setter.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../../patch/pilot.h"

/* Host GNU headers redirect sscanf to C23; camera glibc exports this ABI. */
extern int __isoc99_sscanf(const char *, const char *, ...) __attribute__((format(scanf,2,3)));

/* Native C2 2.01 (2ea02f7) File Format setting page. */
#define ROWS          0x59d72e0ul
#define ROW_SIZE      0xb8u
#define ROW_COUNT     13u
#define PARENT        0x5a86c10ul
#define GET_SLOT      0x5a86c88ul
#define SET_SLOT      0x5a86c90ul
#define POST_SLOT     0x5a86c98ul
#define LABEL_FIRST   0x02ffff10u   /* inside Pilot setString hook range (free sub-slot) */

#define NROW 3u
static const char *labels[NROW] = {"Pilot Test A", "Pilot Test B", "Pilot Test C"};
static const uint32_t row_ids[NROW] = {130, 131, 132};
/* Private UI values, kept out of the native model's real value space. */


static atomic_int installed;
static unsigned long installed_base;

static void logmsg(const char *s)
{
    fprintf(stderr, "PILOT_VMENU %s\n", s);
    fflush(stderr);
}

static uint32_t rd32(const void *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

static uintptr_t rdptr(const void *p)
{
    uintptr_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

static int prot_of(uintptr_t addr, size_t size)
{
    FILE *maps = fopen("/proc/self/maps", "r");
    if (!maps)
        return -1;
    char line[512], perm[5];
    unsigned long start, end;
    int result = -1;
    while (fgets(line, sizeof line, maps)) {
        if (__isoc99_sscanf(line, "%lx-%lx %4s", &start, &end, perm) != 3)
            continue;
        if (addr >= start && addr + size <= end) {
            result = (perm[0] == 'r' ? PROT_READ : 0) |
                     (perm[1] == 'w' ? PROT_WRITE : 0) |
                     (perm[2] == 'x' ? PROT_EXEC : 0);
            break;
        }
    }
    fclose(maps);
    return result;
}

static int writable_patch(uintptr_t addr, const void *before, const void *after,
                          size_t size)
{
    int mode = prot_of(addr, size);
    if (!(mode & PROT_READ))
        return -1;
    uintptr_t page = addr - addr % 4096;
    if (mprotect((void *)page, 4096, PROT_READ | PROT_WRITE) != 0)
        return -1;
    if (memcmp((const void *)addr, before, size) != 0) {
        mprotect((void *)page, 4096, mode);
        return -1;
    }
    memcpy((void *)addr, after, size);
    int ok = memcmp((const void *)addr, after, size) == 0;
    if (mprotect((void *)page, 4096, mode) != 0)
        return -1;
    return ok ? 0 : -1;
}

__attribute__((visibility("default")))
uint32_t pilot_vmenu_label_rid(unsigned int i) { return i < NROW ? LABEL_FIRST + i : 0; }
__attribute__((visibility("default")))
const char *pilot_vmenu_label_text(unsigned int i) { return i < NROW ? labels[i] : NULL; }
__attribute__((visibility("default")))
unsigned int pilot_vmenu_label_count(void) { return NROW; }

__attribute__((visibility("default")))
int pilot_vmenu_install(unsigned long base)
{
    if (atomic_load(&installed))
        return installed_base == base ? 0 : -1;
    installed_base = base;

    /* Display-only validation: verify the data slots are the expected native
     * functions but do not modify them, so the model/encoder path is untouched. */
    if (rdptr((void *)(base + GET_SLOT)) != base + 0x1b8ad34 ||
        rdptr((void *)(base + SET_SLOT)) != base + 0x1bf3f58 ||
        rdptr((void *)(base + POST_SLOT)) != base + 0x1c2466c) {
        logmsg("slot preimage mismatch");
        return -1;
    }

    /* Sanity: native table must still be the expected one. */
    if (rd32((const void *)(base + PARENT + 0x54)) != ROW_COUNT ||
        rdptr((const void *)(base + PARENT + 0x58)) != base + ROWS) {
        logmsg("parent table mismatch");
        return -1;
    }

    /* Clone a real native row (HS8K = index 5), then retarget id/label/value. */
    unsigned char before[ROW_SIZE], clone[ROW_SIZE];
    const unsigned char *hs8k = (const unsigned char *)(base + ROWS + 5 * ROW_SIZE);
    if (rd32(hs8k) != 135 || rd32(hs8k + 4) != 135 || rd32(hs8k + 0x60) != 5) {
        logmsg("HS8K template mismatch");
        return -1;
    }
    for (unsigned i = 0; i < NROW; ++i) {
        uintptr_t at = base + ROWS + i * ROW_SIZE;
        memcpy(before, (const void *)at, ROW_SIZE);
        if (rd32(before) != row_ids[i] || rd32(before + 4) != row_ids[i]) {
            logmsg("row id mismatch");
            return -1;
        }
        memcpy(clone, hs8k, ROW_SIZE);
        memcpy(clone, before, 8);              /* keep id fields */
        uint32_t label = LABEL_FIRST + i;
        memcpy(clone + 8, &label, 4);
        memcpy(clone + 0x10, &label, 4);
        /* row +0x60 (model value) and all other fields stay native. */
        if (writable_patch(at, before, clone, ROW_SIZE) != 0) {
            logmsg("row patch failed");
            return -1;
        }
    }

    atomic_store(&installed, 1);
    logmsg("INSTALLED rows 130/131/132 -> labels 0x02ffff10..12");
    return 0;
}

/* No standalone pilot_module_init / model marker here: this translation unit
 * is linked into the main MNUI.so, whose own entry drives pilot_vmenu_install()
 * when PILOT_A7C2_VMENU_BRIDGE is defined. */
