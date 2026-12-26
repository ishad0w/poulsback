// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Oak Trail HDMI mode arithmetic (poulsback_hdmi_mode.h): the PLL's divisors
 * stay in range, hit the CEA clocks exactly and every clock from 25 to
 * 165 MHz within 0.5 %; the video word's sync and HDMI bits; pipe B's
 * scaled HTOTAL keeps the active width; an InfoFrame's slot packing; the
 * audio clock code, the HCR[10:8] table and an ELD fitted to the buffer. */
#include "../../kernel/display/poulsback_hdmi_mode.h"

#include <stdio.h>
#include <string.h>

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "hdmi-mode check %u line %d: %s\n", checks, __LINE__, #x);             \
        }                                                                                          \
    } while (0)

static void exact(uint32_t clock, uint32_t np, uint32_t nr, uint32_t nf)
{
    struct poulsback_hdmi_pll p = {0};
    CHECK(poulsback_hdmi_pll_find(clock, &p));
    CHECK(p.np == np && p.nr == nr && p.nf == nf);
}

/* An ELD with a monitor name of MNL bytes and SADS 3-byte SADs. */
static uint32_t eld_make(uint8_t eld[128], uint32_t mnl, uint32_t sads)
{
    uint32_t i, baseline = 16 + mnl + 3 * sads;

    for (i = 0; i < 128; i++)
        eld[i] = (uint8_t)(0x40 + i);
    eld[0] = 0x10;
    eld[2] = (uint8_t)((baseline + 3) / 4);
    eld[4] = (uint8_t)(0x40 | mnl);
    eld[5] = (uint8_t)(sads << 4 | 0x5);
    return 4 + 4 * (uint32_t)eld[2];
}

static void audio(void)
{
    static const uint32_t clocks[][2] = {{25175, 0},  {25200, 1},  {27000, 2}, {27027, 3},
                                         {54000, 4},  {54054, 5},  {74176, 6}, {74250, 7},
                                         {148352, 8}, {148500, 9}, {65000, 1}, {108000, 1}};
    static const uint32_t modes[][4] = {
        {1280, 720, 60, 0x400},  {1280, 720, 50, 0x600},  {1920, 1080, 60, 0x200},
        {1920, 1080, 50, 0x400}, {1920, 1080, 24, 0x600}, {1920, 1080, 30, 0x200},
        {1024, 768, 75, 0x300},  {640, 480, 75, 0x000},   {800, 600, 72, 0x100},
        {720, 576, 50, 0x000},   {1680, 1050, 60, 0x600}, {1366, 768, 60, 0x400},
        {1280, 1024, 75, 0x400}, {1440, 900, 60, 0x600},  {1920, 1080, 25, 0x600},
        {1280, 960, 60, 0x600},  {1360, 768, 60, 0x600},  {1440, 480, 60, 0x200},
        {720, 400, 70, 0x000},   {720, 480, 60, 0x000}};
    uint8_t eld[128], out[POULSBACK_HDMI_ELD_MAX];
    uint32_t i, size;

    for (i = 0; i < sizeof(clocks) / sizeof(clocks[0]); i++)
        CHECK(poulsback_hdmi_audio_clock(clocks[i][0]) == clocks[i][1]);
    for (i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        uint32_t hcr = poulsback_hdmi_hcr_audio(modes[i][0], modes[i][1], modes[i][2]);
        CHECK(hcr == modes[i][3]);
        CHECK(!(hcr & ~POULSBACK_HDMI_HCR_AUDIO_MASK));
    }

    /* Fits: copied whole, zero after it. */
    size = eld_make(eld, 8, 2);
    CHECK(size == 36);
    CHECK(poulsback_hdmi_eld_fit(eld, sizeof(eld), 48, out) == 36);
    for (i = 0; i < 36; i++)
        CHECK(out[i] == eld[i]);
    CHECK(out[36] == 0 && out[47] == 0);

    /* Too long: the last SADs dropped, count and length rewritten. */
    size = eld_make(eld, 16, 10);
    CHECK(size == 68);
    CHECK(poulsback_hdmi_eld_fit(eld, sizeof(eld), 48, out) == 48);
    CHECK(out[2] == 11 && out[5] == 0x45 && out[4] == eld[4]);
    for (i = 0; i < 48; i++)
        CHECK(i == 2 || i == 5 || out[i] == eld[i]);
    CHECK(poulsback_hdmi_eld_fit(eld, sizeof(eld), 40, out) == 40);
    CHECK(out[2] == 9 && out[5] == 0x15 && out[39] == 0);

    /* Nothing to send: no SAD fits, no SAD, or a short buffer. */
    CHECK(!poulsback_hdmi_eld_fit(eld, sizeof(eld), 36, out));
    eld_make(eld, 4, 0);
    CHECK(!poulsback_hdmi_eld_fit(eld, sizeof(eld), 48, out));
    size = eld_make(eld, 4, 1);
    CHECK(!poulsback_hdmi_eld_fit(eld, size - 4, 48, out));
    CHECK(poulsback_hdmi_eld_fit(eld, size, 48, out) == size);

    /* A buffer over the audio unit's largest: refused before any byte of OUT
     * is written. */
    {
        uint8_t guarded[POULSBACK_HDMI_ELD_MAX + 4];
        memset(guarded, 0xa5, sizeof(guarded));
        CHECK(!poulsback_hdmi_eld_fit(eld, size, POULSBACK_HDMI_ELD_MAX + 4, guarded));
        for (i = 0; i < sizeof(guarded); i++)
            CHECK(guarded[i] == 0xa5);
    }
}

int main(void)
{
    struct poulsback_hdmi_pll p = {0};
    uint32_t clock, words[POULSBACK_HDMI_DIP_DWORDS];
    uint8_t avi[17] = {0x82, 0x02, 0x0d, 0x00};
    unsigned int i;

    exact(27000, 6, 5, 324);
    exact(74250, 2, 5, 297);
    exact(148500, 1, 5, 297);

    for (clock = POULSBACK_HDMI_CLOCK_MIN_KHZ; clock <= POULSBACK_HDMI_CLOCK_MAX_KHZ; clock += 37) {
        uint64_t vco, got, want = (uint64_t)clock * 10;
        CHECK(poulsback_hdmi_pll_find(clock, &p));
        CHECK(p.np >= 1 && p.np <= 15 && p.nr >= 1 && p.nr <= 64 && p.nf >= 2 && p.nf <= 4095);
        vco = (uint64_t)POULSBACK_HDMI_REF_KHZ * p.nf / p.nr;
        CHECK(vco >= POULSBACK_HDMI_VCO_MIN_KHZ && vco <= POULSBACK_HDMI_VCO_MAX_KHZ);
        got = vco / p.np;
        CHECK((got > want ? got - want : want - got) * 200 <= want);
    }
    CHECK(!poulsback_hdmi_pll_find(1000, &p));

    CHECK(poulsback_hdmi_video_word(true, true, true) == 0x99);
    CHECK(poulsback_hdmi_video_word(false, true, true) == 0x91);
    CHECK(poulsback_hdmi_video_word(true, false, true) == 0x89);
    CHECK(poulsback_hdmi_video_word(false, false, false) == 0x80);

    /* 1080p60: htotal 2200 at 148.5 MHz; 720p60: 1650 at 74.25 MHz. */
    CHECK(poulsback_hdmi_pipe_htotal(2200, 1920, 148500) == (2961u << 16 | 1919u));
    CHECK(poulsback_hdmi_pipe_htotal(1650, 1280, 74250) == (4441u << 16 | 1279u));
    /* Pipe B's 13-bit HTOTAL: 1080p24 (2750 at 74.25 MHz) fits, 720p30
     * (3300 at 74.25 MHz, 8886) and 720p24 (4125 at 59.4 MHz) do not. */
    CHECK(poulsback_hdmi_pipe_htotal_fits(2200, 148500));
    CHECK(poulsback_hdmi_pipe_htotal_fits(1650, 74250));
    CHECK(poulsback_hdmi_pipe_htotal_fits(2750, 74250));
    CHECK(!poulsback_hdmi_pipe_htotal_fits(3300, 74250));
    CHECK(!poulsback_hdmi_pipe_htotal_fits(4125, 59400));

    for (i = 3; i < sizeof(avi); i++)
        avi[i] = (uint8_t)(0x10 + i);
    CHECK(poulsback_hdmi_dip_pack(avi, sizeof(avi), words));
    CHECK(words[0] == 0x000d0282u);
    CHECK(words[1] == 0x16151413u && words[3] == 0x1e1d1c1bu && words[4] == 0x0000201fu);
    CHECK(words[5] == 0 && words[7] == 0);
    CHECK(!poulsback_hdmi_dip_pack(avi, 3, words));
    CHECK(!poulsback_hdmi_dip_pack(avi, 32, words));

    audio();

    printf("hdmi-mode: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
