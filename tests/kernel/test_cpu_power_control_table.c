// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* cpu_power_control's P-state voltage policy (poulsback_cpu_power_control_table.h): which BIOS
 * tables it accepts, the VIDs a ceiling and per-state requests resolve to,
 * and the mV-to-VID rounding. The VAIO P table and fused words are the
 * board's own (_PSS and IA32_PERF_STATUS, docs/hardware/cpu-power.md); the
 * 100 MHz table is built from the Q550's fused words. */
#include "../../kernel/cpu/poulsback_cpu_power_control_table.h"

#include <stdio.h>
#include <string.h>

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "cpu-power-control-table check %u line %d: %s\n", checks, __LINE__,    \
                    #x);                                                                           \
        }                                                                                          \
    } while (0)

static const struct cpu_power_table vaio = {
    4, {1600, 1333, 1066, 800}, {0x0c1f, 0x0a19, 0x0812, 0x060b}};
#define VAIO_TOP 0x0c1f
#define VAIO_BOTTOM 0x060b

static void none(uint8_t req[CPU_POWER_MAX_STATES])
{
    memset(req, CPU_POWER_NONE, CPU_POWER_MAX_STATES);
}

static void tables(void)
{
    struct cpu_power_table t = vaio;
    struct cpu_power_table q = {3, {1500, 1000, 600}, {0x0f1c, 0x0a14, 0x0609}};

    CHECK(cpu_power_table_ok(&vaio, VAIO_TOP, VAIO_BOTTOM));
    CHECK(cpu_power_table_ok(&q, 0x0f1c, 0x0609));          /* 100 MHz bus */
    CHECK(!cpu_power_table_ok(&vaio, 0x0c1e, VAIO_BOTTOM)); /* not the fused top */
    CHECK(!cpu_power_table_ok(&vaio, VAIO_TOP, 0x060a));    /* not the fused bottom */
    CHECK(!cpu_power_table_ok(&vaio, 0, 0x8000));           /* the CPUs disagreed */
    t.word[1] |= 0x4000;                                    /* a bit beyond ratio and VID */
    CHECK(!cpu_power_table_ok(&t, VAIO_TOP, VAIO_BOTTOM));
    t = vaio;
    t.word[1] |= 0x40;
    CHECK(!cpu_power_table_ok(&t, VAIO_TOP, VAIO_BOTTOM));
    t = vaio;
    t.mhz[2] = 1100; /* 3 % off ratio 8 * 133.33 MHz */
    CHECK(!cpu_power_table_ok(&t, VAIO_TOP, VAIO_BOTTOM));
    t = vaio;
    t.word[2] = 0x081a; /* VID rises as the frequency falls */
    CHECK(!cpu_power_table_ok(&t, VAIO_TOP, VAIO_BOTTOM));
    t = vaio;
    t.word[2] = 0x0a12; /* ratio does not fall */
    t.mhz[2] = 1333;
    CHECK(!cpu_power_table_ok(&t, VAIO_TOP, VAIO_BOTTOM));
    /* Every state at ratio * 120 MHz: consistent, but on neither bus clock. */
    t = vaio;
    t.mhz[0] = 1440, t.mhz[1] = 1200, t.mhz[2] = 960, t.mhz[3] = 720;
    CHECK(!cpu_power_table_ok(&t, VAIO_TOP, VAIO_BOTTOM));
    /* A top ratio of 0 derives no bus clock. */
    t = (struct cpu_power_table){1, {1600}, {0x001f}};
    CHECK(!cpu_power_table_ok(&t, 0x001f, 0x001f));
    t = vaio;
    t.n = 0;
    CHECK(!cpu_power_table_ok(&t, VAIO_TOP, VAIO_BOTTOM));
    t.n = CPU_POWER_MAX_STATES + 1;
    CHECK(!cpu_power_table_ok(&t, VAIO_TOP, VAIO_BOTTOM));
}

static void resolve(void)
{
    uint8_t req[CPU_POWER_MAX_STATES], out[CPU_POWER_MAX_STATES], keep[CPU_POWER_MAX_STATES];

    none(req);
    CHECK(cpu_power_resolve(&vaio, CPU_POWER_NONE, req, out));
    CHECK(out[0] == 31 && out[1] == 25 && out[2] == 18 && out[3] == 11);
    /* A ceiling of 0.95 V (VID 19) lowers only the states above it. */
    CHECK(cpu_power_resolve(&vaio, 19, req, out));
    CHECK(out[0] == 19 && out[1] == 19 && out[2] == 18 && out[3] == 11);
    /* The fused bottom (VID 11, 0.85 V) is the floor. */
    CHECK(cpu_power_resolve(&vaio, 11, req, out));
    CHECK(out[0] == 11 && out[3] == 11);
    memcpy(keep, out, sizeof(keep));
    CHECK(!cpu_power_resolve(&vaio, 10, req, out));
    CHECK(!memcmp(keep, out, sizeof(keep))); /* refused: OUT unchanged */
    /* Per-state requests: never above the BIOS VID, never below the floor;
     * a slower state follows a faster one down. */
    req[0] = 22;
    CHECK(cpu_power_resolve(&vaio, CPU_POWER_NONE, req, out));
    CHECK(out[0] == 22 && out[1] == 22 && out[2] == 18 && out[3] == 11);
    req[1] = 26;
    CHECK(!cpu_power_resolve(&vaio, CPU_POWER_NONE, req, out)); /* above the BIOS 25 */
    none(req);
    req[1] = 12;
    CHECK(cpu_power_resolve(&vaio, CPU_POWER_NONE, req, out));
    CHECK(out[0] == 31 && out[1] == 12 && out[2] == 12 && out[3] == 11);
    req[1] = 10; /* below the fused bottom, so the slower states would be too */
    CHECK(!cpu_power_resolve(&vaio, CPU_POWER_NONE, req, out));
    none(req);
    req[3] = 10;
    CHECK(!cpu_power_resolve(&vaio, CPU_POWER_NONE, req, out));
    /* The ceiling also applies over a request. */
    none(req);
    req[0] = 25;
    CHECK(cpu_power_resolve(&vaio, 18, req, out));
    CHECK(out[0] == 18 && out[1] == 18 && out[2] == 18 && out[3] == 11);
}

static void volts(void)
{
    uint8_t vid = 0;

    CHECK(cpu_power_vid_uv(31) == 1100000 && cpu_power_vid_uv(11) == 850000 &&
          cpu_power_vid_uv(28) == 1062500);
    CHECK(cpu_power_uv_vid(937500, &vid) && vid == 18);
    CHECK(cpu_power_uv_vid(950000, &vid) && vid == 19);
    CHECK(cpu_power_uv_vid(949900, &vid) && vid == 18); /* rounds down */
    CHECK(cpu_power_uv_vid(712500, &vid) && vid == 0);
    CHECK(!cpu_power_uv_vid(712400, &vid));
    CHECK(cpu_power_uv_vid(2000000, &vid) && vid == CPU_POWER_VID_MASK);
    CHECK(cpu_power_word(&vaio, 0, 18) == 0x0c12 && cpu_power_word(&vaio, 3, 11) == 0x060b);
}

/* The sysfs values: exact tokens, at most a trailing newline. */
static void parse(void)
{
    uint32_t uv = 1, khz = 1;

    CHECK(cpu_power_parse_mv("950", &uv) && uv == 950000);
    CHECK(cpu_power_parse_mv("937.5\n", &uv) && uv == 937500);
    CHECK(cpu_power_parse_mv("0", &uv) && uv == 0);
    CHECK(cpu_power_parse_mv("2000", &uv) && uv == 2000000);
    CHECK(!cpu_power_parse_mv("2001", &uv) && !cpu_power_parse_mv("12345", &uv));
    CHECK(!cpu_power_parse_mv("", &uv) && !cpu_power_parse_mv("\n", &uv) &&
          !cpu_power_parse_mv(".5", &uv));
    CHECK(!cpu_power_parse_mv("950\nxyz", &uv) && !cpu_power_parse_mv("950 ", &uv));
    CHECK(!cpu_power_parse_mv("937.", &uv) && !cpu_power_parse_mv("937.55", &uv));
    CHECK(!cpu_power_parse_mv("-950", &uv) && !cpu_power_parse_mv("+950", &uv));
    CHECK(!cpu_power_parse_mv("950\n\n", &uv) && uv == 2000000); /* a refusal leaves UV alone */
    CHECK(cpu_power_parse_state("1600000 937.5\n", &khz, &uv) && khz == 1600000 && uv == 937500);
    CHECK(cpu_power_parse_state("1333000 0", &khz, &uv) && khz == 1333000 && uv == 0);
    CHECK(!cpu_power_parse_state("1600000x 950", &khz, &uv) &&
          !cpu_power_parse_state("1600000  950", &khz, &uv));
    CHECK(!cpu_power_parse_state(" 950", &khz, &uv) &&
          !cpu_power_parse_state("1600000", &khz, &uv));
    CHECK(!cpu_power_parse_state("123456789 950", &khz, &uv) && khz == 1333000);
}

int main(void)
{
    tables();
    resolve();
    volts();
    parse();
    printf("cpu-power-control-table: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
