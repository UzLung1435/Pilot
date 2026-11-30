/*
 * Host-side logic test for pilot_cp_probe.c.
 *
 * It fakes the CP address space with the local stock cpapp-b.bin so the
 * module's calibration, byte probes and page-table walk can be checked
 * without a camera:
 *
 *   PA 0x00108000..0x00C2F490  -> image[pa - 0x108000]      (identity boot+code)
 *   PA 0x01B88000..0x01F0E6B84 -> image[0xB28000 + pa - 0x1B88000] (readonly)
 *   PA 0x01B00000              -> synthetic 16 KiB L1 table
 *   PA 0x01B10000              -> synthetic 4 KiB L2 table
 *   PA 0x00108F0C              -> 0x00128000   (segment PA base)
 *   PA 0x00108F1C              -> 0x01B00000   (L1 base)
 *   PA 0x00108D98 / 0x00108D9C -> 0x01B10000 / 1  (L2 pool)
 *
 * The synthetic tables say: cave page 0xC63000 -> 0x63F (XN=1), hook page
 * 0x4B3000 -> 0x63E (XN=0), code page 0x128000 -> 0x63E (XN=0).  A correct
 * module must therefore select the "pa" form and print cave NOEXEC, hook EXEC.
 *
 * Build/run:
 *   gcc -std=c11 -O1 -Wall -Wextra -Werror -DPILOT_MODEL_A7C2 \
 *       -I ../../patch test_host.c pilot_cp_probe.c -o test_host
 *   ./test_host ../../../oldProjects/FlashDir/backup1.4/candidate/cpapp-b.bin
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../patch/pilot.h"

PilotStatus pilot_module_init(const PilotApi *api);

static uint8_t *g_img;
static size_t g_img_len;
static uint8_t g_l1[16384];
static uint8_t g_l2[4096];

static int map_pa(uint64_t pa, size_t len, const uint8_t **out, size_t *avail)
{
    if (pa >= 0x00108000ull && pa < 0x00108000ull + g_img_len) {
        size_t off = (size_t)(pa - 0x00108000ull);
        *out = g_img + off;
        *avail = g_img_len - off;
        return off + len <= g_img_len;
    }
    if (pa >= 0x01B00000ull && pa < 0x01B04000ull) {
        *out = g_l1 + (pa - 0x01B00000ull);
        *avail = 16384;
        return (pa - 0x01B00000ull) + len <= 16384u;
    }
    if (pa >= 0x01B10000ull && pa < 0x01B11000ull) {
        *out = g_l2 + (pa - 0x01B10000ull);
        *avail = 4096;
        return (pa - 0x01B10000ull) + len <= 4096u;
    }
    return 0;
}

static int fake_u32(uint64_t pa, uint32_t v, void *out, size_t len)
{
    uint8_t b[4];

    (void)pa;
    memcpy(b, &v, 4);
    if (len > 4u)
        return 0;
    memcpy(out, b, len);
    return 1;
}

static PilotStatus host_read(uint64_t addr, void *out, size_t len)
{
    uint32_t v;
    const uint8_t *p;
    size_t avail;

    if (addr == 0x00108F0Cu)
        v = 0x00128000u;
    else if (addr == 0x00108F1Cu)
        v = 0x01B00000u;
    else if (addr == 0x00108D98u)
        v = 0x01B10000u;
    else if (addr == 0x00108D9Cu)
        v = 1u;
    else
        v = 0u;
    if (v != 0u || addr == 0x00108F0Cu)
        return fake_u32(addr, v, out, len) ? PILOT_STATUS_OK
                                           : PILOT_STATUS_RANGE;
    if (!map_pa(addr, len, &p, &avail))
        return PILOT_STATUS_IO;
    memcpy(out, p, len);
    return PILOT_STATUS_OK;
}

static PilotStatus host_log(const PilotModuleLogApi *log, const char *message)
{
    (void)log;
    printf("%s\n", message);
    return PILOT_STATUS_OK;
}

static void put_l1(uint32_t index, uint32_t value)
{
    memcpy(g_l1 + index * 4u, &value, 4);
}

static void put_l2(uint32_t index, uint32_t value)
{
    memcpy(g_l2 + index * 4u, &value, 4);
}

int main(int argc, char **argv)
{
    static PilotCpMemApi cp_mem;
    static PilotModuleLogApi mlog;
    static PilotApi api;
    FILE *fp;
    long size;

    if (argc < 2) {
        fprintf(stderr, "usage: %s <cpapp-b.bin>\n", argv[0]);
        return 2;
    }
    fp = fopen(argv[1], "rb");
    if (!fp) {
        perror("open image");
        return 2;
    }
    fseek(fp, 0, SEEK_END);
    size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (size <= 0) {
        fclose(fp);
        return 2;
    }
    g_img = (uint8_t *)malloc((size_t)size);
    if (!g_img || fread(g_img, 1, (size_t)size, fp) != (size_t)size) {
        fclose(fp);
        return 2;
    }
    fclose(fp);
    g_img_len = (size_t)size;

    /* Synthetic page tables: one page-table descriptor per 1 MiB. */
    put_l1(1u, 0x01B10001u);   /* 0x00100000..0x001FFFFF -> L2 */
    put_l1(4u, 0x01B10001u);   /* 0x00400000..                */
    put_l1(0xCu, 0x01B10001u); /* 0x00C00000..                */
    put_l2(0x28u, 0x0000063Eu);/* 0x00128000: XN=0 */
    put_l2(0xB3u, 0x0000063Eu);/* 0x004B3000: XN=0 */
    put_l2(0x63u, 0x0000063Fu);/* 0x00C63000: XN=1 (stock readonly) */
    put_l2(0x64u, 0x0000063Fu);/* 0x00C64000: XN=1 */

    memset(&cp_mem, 0, sizeof(cp_mem));
    cp_mem.struct_size = sizeof(cp_mem);
    cp_mem.read = host_read;
    memset(&mlog, 0, sizeof(mlog));
    mlog.print = host_log;
    memset(&api, 0, sizeof(api));
    api.abi_version = PILOT_ABI_VERSION;
    api.struct_size = sizeof(api);
    api.feature_flags = PILOT_FEATURE_CP_MEMORY;
    api.cp_mem = &cp_mem;
    api.mlog = &mlog;

    {
        PilotStatus st = pilot_module_init(&api);
        printf("pilot_module_init -> %d\n", (int)st);
    }
    return 0;
}
