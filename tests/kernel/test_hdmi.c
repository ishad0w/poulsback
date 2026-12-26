// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The Oak Trail HDMI output (poulsback_hdmi.c) on CPU stand-ins (hdmi-mocks):
 * the function's setup and teardown; the hotplug on the GPU's IIR bit 17 before
 * the connector exists, or after its init failed, acknowledged and never
 * probed, and after it queued; pipe B's mode set and
 * DPMS with the order of its pipe, transcoder and plane writes, the output word, the vblank on
 * once the frame counter runs again and audio with the probed sink's ELD; the ELD
 * the codec gets is the one the last probe copied, not connector->eld as a later
 * GETCONNECTOR rewrites it;
 * a sink swapped behind one hotplug edge gets its own ELD, a replug of the same
 * sink rewrites nothing; a mode set whose reset release never
 * went out holds the unit: DPMS on then starts neither the pipe, its plane, its
 * vblank nor the output, and the pipe reads as held; system sleep with the
 * pipe off quiets the line and resumes; a DDC transfer switches the pins to
 * the engine, reads an EDID block whose status bits the interrupt took, ends in
 * an error when the engine never answers and leaves a held unit alone; a setup
 * that fails returns all it took. After each case: no lock taken twice or
 * released unheld, no power, display or I2C reference left. */
#include "../../kernel/display/poulsback_hdmi.c"

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "hdmi check %u line %d: %s\n", checks, __LINE__, #x);                  \
        }                                                                                          \
    } while (0)

/* The audio unit behind BAR 1: AUD_CNTL_ST reports a 12-dword ELD buffer; a
 * write with its address field clear rewinds the buffer's write pointer. */
#define MODEL_ELD_DWORDS 12u
static u32 aud_index, aud_config, aud_cntl_st, aud_ptr, aud_eld_writes;
static u8 codec_eld[4 * MODEL_ELD_DWORDS];
/* The SCU's IPC: busy from its Nth command on (0: never). */
static unsigned int scu_commands, scu_busy_from;
/* The GPU's display registers; pipe B's frame counter (HW-GMA600-013) counts
 * 60 Hz frames from 0 while the pipe and the output run and keeps its value
 * otherwise. */
static u32 gpu[0x80000 / 4];
static bool frames_run;
static u64 frames_start_us;
static u32 frames_kept;

static u32 frame_now(void)
{
    return frames_run ? (u32)((mock_now_us - frames_start_us) / 16667) : frames_kept;
}
static void frames_update(void)
{
    bool run = (gpu[PIPEBCONF / 4] & PIPEACONF_ENABLE) &&
               (mock_bar0[HDMI_VIDEO / 4] & POULSBACK_HDMI_VIDEO_ENABLE);
    if (run == frames_run)
        return;
    if (run)
        frames_start_us = mock_now_us;
    else
        frames_kept = frame_now();
    frames_run = run;
}
u32 mock_reg_read(u32 reg)
{
    u32 f;
    frames_update();
    f = frame_now();
    if (reg == PIPEBFRAMEHIGH)
        return f >> 8 & PIPE_FRAME_HIGH_MASK;
    if (reg == PIPEBFRAMEPIXEL)
        return (f & 0xff) << PIPE_FRAME_LOW_SHIFT;
    return gpu[reg / 4];
}
/* The writes to pipe B's, its transcoder's and its plane's registers and the waits for a vblank, in
 * order. */
#define VBLANK_WAIT 0xffffffffu
struct pipe_write {
    u32 reg, value;
};
static struct pipe_write pipe_writes[32];
static unsigned int pipe_write_count;
static void pipe_write_add(u32 reg, u32 value)
{
    if (pipe_write_count < ARRAY_SIZE(pipe_writes))
        pipe_writes[pipe_write_count] = (struct pipe_write){reg, value};
    pipe_write_count++;
}
void mock_vblank_wait(void)
{
    pipe_write_add(VBLANK_WAIT, 0);
}
void mock_reg_write(u32 reg, u32 value)
{
    if (reg == PIPEBCONF || reg == PIPEBSRC || reg == DSPBPOS || reg == DSPBCNTR ||
        reg == DSPBSURF || reg == PCH_PIPEBCONF)
        pipe_write_add(reg, value);
    if (reg == PIPEBCONF)
        value =
            value & PIPEACONF_ENABLE ? value | PIPEACONF_PIPE_STATE : value & ~PIPEACONF_PIPE_STATE;
    gpu[reg / 4] = value;
    frames_update();
}

static bool in(const void *addr, const void *base, size_t size)
{
    return (const char *)addr >= (const char *)base &&
           (const char *)addr < (const char *)base + size;
}
static u32 *aud_reg(u32 index)
{
    switch (index - HDMI_AUD_BASE) {
    case AUD_CONFIG:
        return &aud_config;
    case AUD_CNTL_ST:
        return &aud_cntl_st;
    default:
        return NULL;
    }
}
/* The DDC engine as the interrupt sees it (its protocol is hdmi-ddc's): each GO or NEXT of a read
 * puts the next 64 bytes, counting up from 1, in the FIFO and raises FULL; after the last DONE, with
 * or without a FULL of its own before it. An enabled bit latches and interrupts at once. */
static bool ddc_answers, ddc_last_full;
static u32 ddc_at;
static void ddc_raise(u32 bit)
{
    mock_bar0[POULSBACK_HDMI_HISR / 4] |= bit & mock_bar0[POULSBACK_HDMI_HICR / 4];
    mock_irq_handler(16, mock_irq_arg);
}
static void ddc_engine(u32 hcr)
{
    const u32 left = (hcr >> 20) - ddc_at, n = left < 64 ? left : 64;
    u8 *fifo = (u8 *)&mock_bar0[POULSBACK_HDMI_HI2CRDB0 / 4];

    for (u32 i = 0; i < n; i++)
        fifo[i] = (u8)++ddc_at;
    if (n < left || ddc_last_full)
        ddc_raise(POULSBACK_HDMI_I2C_FULL);
    if (n == left)
        ddc_raise(POULSBACK_HDMI_I2C_DONE);
}
static unsigned int mock_bar0_reads;
u32 ioread32(const void *addr)
{
    if (in(addr, mock_bar0, sizeof(mock_bar0)))
        mock_bar0_reads++;
    if (in(addr, mock_bar1, sizeof(mock_bar1))) {
        u32 *r = aud_reg(aud_index);
        if ((const char *)addr - (const char *)mock_bar1 == HDMI_AUD_DATA && r)
            return r == &aud_cntl_st ? (aud_cntl_st & ~AUD_ELD_ADDR) | MODEL_ELD_DWORDS << 9 |
                                           (aud_ptr << 5 & AUD_ELD_ADDR)
                                     : *r;
        return 0;
    }
    if (in(addr, mock_scu, sizeof(mock_scu)) && (const char *)addr - (const char *)mock_scu == 4)
        return scu_busy_from && scu_commands >= scu_busy_from;
    if (addr == &mock_bar0[POULSBACK_HDMI_HISR / 4]) /* the I2C bits only while enabled */
        return *(const u32 *)addr & (mock_bar0[POULSBACK_HDMI_HICR / 4] | ~POULSBACK_HDMI_I2C_BITS);
    return *(const u32 *)addr;
}
void iowrite32(u32 value, void *addr)
{
    if (in(addr, mock_bar1, sizeof(mock_bar1))) {
        size_t at = (size_t)((char *)addr - (char *)mock_bar1);
        u32 *r = aud_reg(aud_index);
        if (at == HDMI_AUD_INDEX) {
            aud_index = value;
        } else if (at == HDMI_AUD_DATA && aud_index == HDMI_AUD_BASE + AUD_HDMIW_EDID) {
            if (aud_ptr < MODEL_ELD_DWORDS)
                memcpy(&codec_eld[4 * aud_ptr++], &value, 4);
            aud_eld_writes++;
        } else if (at == HDMI_AUD_DATA && r) {
            if (r == &aud_cntl_st && !(value & AUD_ELD_ADDR))
                aud_ptr = 0;
            *r = value & ~(AUD_ELD_ADDR | 0x1fu << 9);
        }
        return;
    }
    if (in(addr, mock_scu, sizeof(mock_scu)) && (char *)addr - (char *)mock_scu == 0)
        scu_commands++;
    if (addr == &mock_bar0[POULSBACK_HDMI_HISR / 4]) {
        mock_bar0[POULSBACK_HDMI_HISR / 4] &= ~value;
        return;
    }
    *(u32 *)addr = value;
    if (ddc_answers && addr == &mock_bar0[POULSBACK_HDMI_HI2CHCR / 4] && value) {
        *(u32 *)addr = value & ~POULSBACK_HDMI_HCR_NEXT;
        ddc_engine(value);
    }
    frames_update();
}

/* A sink's ELD: version 2, a 4-byte monitor name, one LPCM SAD. */
static void make_eld(u8 *eld, const char *name, u8 rates)
{
    memset(eld, 0, MAX_ELD_BYTES);
    eld[0] = 0x10;
    eld[2] = 6; /* 24 baseline bytes */
    eld[4] = 4;
    eld[5] = 1 << 4;
    memcpy(&eld[20], name, 4);
    eld[24] = 0x09;
    eld[25] = rates;
    eld[26] = 0x07;
}
static bool codec_has(const u8 *eld)
{
    return !memcmp(codec_eld, eld, 28) && aud_ptr == MODEL_ELD_DWORDS;
}

static struct drm_psb_private priv;
static struct gma_crtc crtc = {.pipe = 1};
static int bases;
/* gma500's base: the plane's format, on no pipe yet, and its surface. */
#define MODEL_FORMAT 0x18000000u
#define MODEL_SURFACE 0x00780000u
static int mode_set_base(struct drm_crtc *c, int x, int y, struct drm_framebuffer *old_fb)
{
    (void)c, (void)x, (void)y, (void)old_fb;
    bases++;
    mock_reg_write(DSPBCNTR, MODEL_FORMAT);
    mock_reg_write(DSPBSURF, MODEL_SURFACE);
    return 0;
}
static const struct drm_crtc_helper_funcs crtc_funcs = {.mode_set_base = mode_set_base};
static struct edid sink_edid;
/* CEA 1280x720@60, positive syncs. */
static struct drm_display_mode mode_720p = {
    .clock = 74250,
    .hdisplay = 1280,
    .vdisplay = 720,
    .htotal = 1650,
    .vtotal = 750,
    .crtc_hdisplay = 1280,
    .crtc_hblank_start = 1280,
    .crtc_hblank_end = 1650,
    .crtc_hsync_start = 1390,
    .crtc_hsync_end = 1430,
    .crtc_htotal = 1650,
    .crtc_vdisplay = 720,
    .crtc_vblank_start = 720,
    .crtc_vblank_end = 750,
    .crtc_vsync_start = 725,
    .crtc_vsync_end = 730,
    .crtc_vtotal = 750,
    .flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC,
};

/* CRTC states atomic check passes: one that routes the HDMI connector (index 2),
 * one that routes another. */
static const struct drm_crtc_state routed = {.active = true, .connector_mask = 1U << 2},
                                   elsewhere = {.active = true, .connector_mask = 1U << 0};

static struct poulsback_hdmi *setup(bool output)
{
    memset(&priv, 0, sizeof(priv));
    memset(mock_bar0, 0, sizeof(mock_bar0));
    memset(gpu, 0, sizeof(gpu));
    memset(codec_eld, 0, sizeof(codec_eld));
    aud_config = aud_cntl_st = aud_ptr = aud_eld_writes = 0;
    scu_commands = scu_busy_from = 0;
    frames_run = false;
    frames_kept = 253; /* a measured boot's last count */
    mock_pdev = (struct pci_dev){.irq = 16};
    mock_sink_edid = &sink_edid;
    make_eld(mock_sink_eld, "MONA", 0x07);
    gpu[HDMI_DPLL_CTRL / 4] = HDMI_DPLL_PWRDN;
    crtc.base = (struct drm_crtc){.dev = &priv.dev, .helper_private = &crtc_funcs};
    CHECK(!poulsback_hdmi_setup(&priv.dev) && priv.hdmi && mock_irq_handler &&
          priv.hdmi->ddc.added);
    if (output && priv.hdmi) {
        poulsback_hdmi_output_init(&priv.dev);
        priv.hdmi->encoder.base.crtc = &crtc.base;
        priv.hdmi->connector.base.index = 2;
    }
    return priv.hdmi;
}
static void teardown(struct poulsback_hdmi *hdmi)
{
    poulsback_hdmi_quiesce(&priv.dev);
    poulsback_hdmi_teardown(&priv.dev);
    /* The PCI shutdown leaves the DDC adapter: a /dev/i2c-N may be open. */
    CHECK(hdmi->ddc.added == priv.poulsback_shut_down);
    drmm_kfree(&priv.dev, hdmi);
    CHECK(!mock_deadlocks && !mock_unbalanced);
    CHECK(!mock_power_refs && !mock_display_users && !mock_i2c_users);
    CHECK(!mock_mapped && !mock_pdev.refs && !mock_pdev.enabled && !mock_allocs);
    CHECK(!mock_bad_probes && !mock_irq_handler);
    mock_deadlocks = mock_unbalanced = 0;
}

static void shutdown_keeps_ddc(void)
{
    struct poulsback_hdmi *hdmi = setup(true);

    priv.poulsback_shut_down = true;
    teardown(hdmi);
}

/* The connector probed (GETCONNECTOR, under mode_config.mutex). */
static void probe(struct poulsback_hdmi *hdmi)
{
    mutex_lock(&priv.dev.mode_config.mutex);
    drm_helper_probe_single_connector_modes(&hdmi->connector.base, 2048, 2048);
    mutex_unlock(&priv.dev.mode_config.mutex);
}

/* psb_intel_crtc_set_mode's calls on pipe B, then the encoder's DPMS on. The pipe's DPMS on follows
 * a refused mode set too, which the commit leaves out: it must light nothing either way. */
static int mode_set(struct poulsback_hdmi *hdmi)
{
    struct drm_display_mode mode = mode_720p;
    int ret;
    poulsback_hdmi_crtc_dpms(&crtc.base, DRM_MODE_DPMS_OFF);
    hdmi_encoder_mode_set(&hdmi->encoder.base, &mode, &mode);
    ret = poulsback_hdmi_crtc_mode_set(&crtc.base, &mode, &mode, 0, 0, NULL);
    poulsback_hdmi_crtc_dpms(&crtc.base, DRM_MODE_DPMS_ON);
    hdmi_encoder_dpms(&hdmi->encoder.base, DRM_MODE_DPMS_ON);
    mock_run(&hdmi->audio_packets.work);
    return ret;
}

/* The hotplug on the GPU's IIR bit 17: never a probe before the connector. */
static void hotplug_before_output(void)
{
    struct poulsback_hdmi *hdmi = setup(false);
    mock_bar0[POULSBACK_HDMI_HISR / 4] = HDMI_HPD;
    mock_bar0[HDMI_HSR / 4] = HDMI_HSR_HPD;
    CHECK(poulsback_hdmi_hotplug(&priv.dev) == 1);
    CHECK(!(mock_bar0[POULSBACK_HDMI_HISR / 4] & HDMI_HPD) && !hdmi->hotplug.queued);
    mock_run(&hdmi->hotplug);
    poulsback_hdmi_output_init(&priv.dev);
    CHECK(hdmi->output && mock_bar0[POULSBACK_HDMI_HICR / 4] & HDMI_HPD);
    mock_bar0[POULSBACK_HDMI_HISR / 4] = HDMI_HPD;
    CHECK(poulsback_hdmi_hotplug(&priv.dev) == 1 && hdmi->hotplug.queued);
    mock_run(&hdmi->hotplug);
    CHECK(mock_hpd_events == 1 && mock_probes == 1 && hdmi->eld[20] == 'M');
    /* The outputs' end waits for a hotplug on its way. */
    mock_bar0[POULSBACK_HDMI_HISR / 4] = HDMI_HPD;
    CHECK(poulsback_hdmi_hotplug(&priv.dev) == 1 && hdmi->hotplug.queued);
    poulsback_hdmi_hotplug_flush(&priv.dev);
    CHECK(mock_hpd_events == 2 && !hdmi->hotplug.queued);
    teardown(hdmi);
    mock_hpd_events = mock_probes = 0;

    /* A connector whose init failed: no output, the edge acknowledged only. */
    mock_connector_init_fails = true;
    hdmi = setup(true);
    mock_connector_init_fails = false;
    mock_bar0[POULSBACK_HDMI_HISR / 4] = HDMI_HPD;
    CHECK(!hdmi->output && poulsback_hdmi_hotplug(&priv.dev) == 1 && !hdmi->hotplug.queued);
    mock_run(&hdmi->hotplug);
    teardown(hdmi);
    mock_hpd_events = mock_probes = 0;
}

/* The hotplug work rebuilds the output word from the mode under audio_lock;
 * the encoder's mode set writes both under it too, so the work never pairs
 * the new word with the old mode (whose polarities DPMS on would then send). */
static void mode_set_under_audio_lock(void)
{
    struct poulsback_hdmi *hdmi = setup(true);
    struct drm_display_mode mode = mode_720p;
    unsigned int takes = hdmi->audio_lock.takes;
    hdmi_encoder_mode_set(&hdmi->encoder.base, &mode, &mode);
    CHECK(hdmi->audio_lock.takes == takes + 1 && !hdmi->audio_lock.held);
    CHECK(hdmi->mode.clock == mode.clock && hdmi->video & POULSBACK_HDMI_VIDEO_HSYNC_HIGH);
    teardown(hdmi);
}

static bool wrote(const struct pipe_write *want, unsigned int count)
{
    bool same = pipe_write_count == count && !memcmp(pipe_writes, want, count * sizeof(*want));

    for (unsigned int i = 0; !same && i < pipe_write_count && i < ARRAY_SIZE(pipe_writes); i++)
        fprintf(stderr, "pipe write %u: 0x%05x 0x%08x\n", i, pipe_writes[i].reg,
                pipe_writes[i].value);
    pipe_write_count = 0;
    return same;
}
/* The mode set gives the plane its base before it binds the plane to pipe B and enables nothing.
 * DPMS on starts the pipe and its transcoder and waits for a vblank before the plane, off stops the
 * plane before both; the plane's enable latches with the surface written after it. A pipe without
 * a framebuffer runs alone. */
static void pipe_and_plane_order(void)
{
    static const u32 bound = MODEL_FORMAT | DISPPLANE_GAMMA_ENABLE | DISPPLANE_SEL_PIPE_B;
    static const struct pipe_write set[] = {{PIPEBSRC, 1279u << 16 | 719u},
                                            {DSPBPOS, 0},
                                            {DSPBCNTR, MODEL_FORMAT},
                                            {DSPBSURF, MODEL_SURFACE},
                                            {DSPBCNTR, bound}},
                                   on[] = {{PIPEBCONF, PIPEACONF_ENABLE},
                                           {PCH_PIPEBCONF, PIPEACONF_ENABLE},
                                           {VBLANK_WAIT, 0},
                                           {DSPBCNTR, bound | DISPLAY_PLANE_ENABLE},
                                           {DSPBSURF, MODEL_SURFACE}},
                                   off[] = {{DSPBCNTR, bound},
                                            {DSPBSURF, MODEL_SURFACE},
                                            {PIPEBCONF, PIPEACONF_PIPE_STATE},
                                            {PCH_PIPEBCONF, 0}},
                                   bare_off[] = {{PIPEBCONF, PIPEACONF_PIPE_STATE},
                                                 {PCH_PIPEBCONF, 0}};
    struct poulsback_hdmi *hdmi = setup(true);
    struct drm_display_mode mode = mode_720p;

    pipe_write_count = 0;
    CHECK(!poulsback_hdmi_crtc_mode_set(&crtc.base, &mode, &mode, 0, 0, NULL));
    CHECK(wrote(set, ARRAY_SIZE(set)));
    poulsback_hdmi_crtc_dpms(&crtc.base, DRM_MODE_DPMS_ON);
    CHECK(wrote(on, ARRAY_SIZE(on)));
    poulsback_hdmi_crtc_dpms(&crtc.base, DRM_MODE_DPMS_OFF);
    CHECK(wrote(off, ARRAY_SIZE(off)));
    mock_plane_shown = false;
    poulsback_hdmi_crtc_dpms(&crtc.base, DRM_MODE_DPMS_ON);
    CHECK(wrote(on, 3));
    poulsback_hdmi_crtc_dpms(&crtc.base, DRM_MODE_DPMS_OFF);
    CHECK(wrote(bare_off, 2));
    mock_plane_shown = true;
    bases = 0;
    teardown(hdmi);
}

/* A mode set and DPMS: the output word, the vblank once the counter runs, and
 * audio with the probed sink's ELD, whatever connector->eld holds later. */
static void mode_set_audio(void)
{
    struct poulsback_hdmi *hdmi = setup(true);
    u8 junk[MAX_ELD_BYTES], sink[MAX_ELD_BYTES];
    const int luts = mock_luts;
    memcpy(sink, mock_sink_eld, sizeof(sink));
    mock_bar0[HDMI_HSR / 4] = HDMI_HSR_HPD;
    probe(hdmi);
    CHECK(!mode_set(hdmi) && bases == 1 && mock_luts == luts + 1);
    CHECK(gpu[PIPEBCONF / 4] & PIPEACONF_ENABLE && gpu[DSPBCNTR / 4] & DISPLAY_PLANE_ENABLE);
    CHECK(mock_bar0[HDMI_VIDEO / 4] ==
          (POULSBACK_HDMI_VIDEO_ENABLE | POULSBACK_HDMI_VIDEO_HSYNC_HIGH |
           POULSBACK_HDMI_VIDEO_VSYNC_HIGH | POULSBACK_HDMI_VIDEO_HDMI));
    CHECK(crtc.base.vblank_on == 1 && !hdmi->vblank_pending && frames_run);
    CHECK(hdmi->audio && codec_has(sink) && aud_cntl_st & AUD_ELD_VALID);
    /* DPMS off and on, with GETCONNECTOR rewriting connector->eld meanwhile
     * (here: another, valid ELD in it): the codec gets the probed one. */
    hdmi_encoder_dpms(&hdmi->encoder.base, DRM_MODE_DPMS_OFF);
    CHECK(!hdmi->audio && !mock_bar0[HDMI_VIDEO / 4] && !(aud_cntl_st & AUD_ELD_VALID));
    make_eld(junk, "JUNK", 0x01);
    memcpy(hdmi->connector.base.eld, junk, sizeof(junk));
    hdmi_encoder_dpms(&hdmi->encoder.base, DRM_MODE_DPMS_ON);
    mock_run(&hdmi->audio_packets.work);
    CHECK(hdmi->audio && codec_has(sink));
    /* Another sink behind one edge: its own ELD; the same sink again: no
     * rewrite. */
    make_eld(mock_sink_eld, "MONB", 0x05);
    mock_bar0[POULSBACK_HDMI_HISR / 4] = HDMI_HPD;
    CHECK(poulsback_hdmi_hotplug(&priv.dev) == 1);
    mock_run(&hdmi->hotplug);
    mock_run(&hdmi->audio_packets.work);
    CHECK(hdmi->audio && codec_has(mock_sink_eld) && aud_cntl_st & AUD_ELD_VALID);
    aud_eld_writes = 0;
    mock_bar0[POULSBACK_HDMI_HISR / 4] = HDMI_HPD;
    CHECK(poulsback_hdmi_hotplug(&priv.dev) == 1);
    mock_run(&hdmi->hotplug);
    CHECK(hdmi->audio && !aud_eld_writes && codec_has(mock_sink_eld));
    /* The sink gone: audio off at once. */
    mock_bar0[HDMI_HSR / 4] = 0;
    mock_bar0[POULSBACK_HDMI_HISR / 4] = HDMI_HPD;
    CHECK(poulsback_hdmi_hotplug(&priv.dev) == 1);
    mock_run(&hdmi->hotplug);
    CHECK(!hdmi->audio && !(aud_cntl_st & AUD_ELD_VALID));
    poulsback_hdmi_crtc_dpms(&crtc.base, DRM_MODE_DPMS_OFF);
    CHECK(!(gpu[PIPEBCONF / 4] & PIPEACONF_ENABLE) && gpu[HDMI_DPLL_CTRL / 4] & HDMI_DPLL_PWRDN);
    CHECK(!poulsback_hdmi_pipe_held(&crtc.base, &routed));
    teardown(hdmi);
    bases = 0;
    crtc.base.vblank_on = crtc.base.vblank_offs = 0;
    mock_hpd_events = mock_probes = 0;
}

/* A reset whose release never went out (BUSY_FROM 1), or went out with no
 * completion seen (2): the unit held for the boot, its
 * interrupt and transmitter registers untouched from the reset on. */
static void held_unit(unsigned int busy_from)
{
    struct poulsback_hdmi *hdmi = setup(true);
    int refs = mock_module_refs, probes;
    u32 hicr;
    mock_bar0[HDMI_HSR / 4] = HDMI_HSR_HPD;
    probe(hdmi);
    scu_busy_from = busy_from;
    memset(mock_bar0, 0xa5, sizeof(mock_bar0));
    mock_bar0[HDMI_HSR / 4] = HDMI_HSR_HPD;
    CHECK(mode_set(hdmi) == -EIO && !bases && mock_module_refs == refs + 1);
    CHECK(scu_commands == busy_from && hdmi_held(hdmi));
    hicr = mock_bar0[POULSBACK_HDMI_HICR / 4];
    CHECK(!hicr && mock_bar0[POULSBACK_HDMI_HISR / 4] == 0xa5a5a5a5u);
    CHECK(mock_bar0[HDMI_HBLANK / 4] == 0xa5a5a5a5u);
    CHECK(!(gpu[PIPEBCONF / 4] & PIPEACONF_ENABLE) && !(gpu[PCH_PIPEBCONF / 4] & PIPEACONF_ENABLE));
    CHECK(!(gpu[DSPBCNTR / 4] & DISPLAY_PLANE_ENABLE) && mock_bar0[HDMI_VIDEO / 4] == 0xa5a5a5a5u);
    CHECK(!crtc.base.vblank_on && !hdmi->vblank_pending && !hdmi->audio);
    /* Held for the boot, keyed on the HDMI connector's routing. */
    CHECK(poulsback_hdmi_pipe_held(&crtc.base, &routed));
    CHECK(!poulsback_hdmi_pipe_held(&crtc.base, &elsewhere));
    /* The connector reads no sink, and the hotplug work tells fbdev and the
     * clients (no probe of the unit). */
    CHECK(hdmi->hotplug.queued && !mock_hpd_events);
    probes = mock_probes;
    mock_run(&hdmi->hotplug);
    CHECK(mock_hpd_events == 1 && mock_probes == probes);
    CHECK(hdmi_detect(&hdmi->connector.base, false) == connector_status_disconnected);
    /* A second mode set is refused before any write. */
    gpu[HDMI_DPLL_CTRL / 4] = HDMI_DPLL_PWRDN;
    CHECK(mode_set(hdmi) == -EIO && gpu[HDMI_DPLL_CTRL / 4] == HDMI_DPLL_PWRDN);
    CHECK(!(gpu[PIPEBCONF / 4] & PIPEACONF_ENABLE));
    teardown(hdmi);
    mock_module_refs = refs;
    crtc.base.vblank_on = crtc.base.vblank_offs = 0;
    mock_hpd_events = mock_probes = 0;
}

/* After the GPU's logical removal (drm_dev_unplug) and
 * before the unload's quiesce, the function's own line still acknowledges
 * its hotplug (HISR, its own interrupt), but the work it queues reads and
 * writes nothing: no probe, no display user, no register. */
static void hotplug_after_unplug(void)
{
    struct poulsback_hdmi *hdmi = setup(true);
    static u32 bar0_before[sizeof(mock_bar0) / 4];
    int probes = mock_probes, events = mock_hpd_events;

    mock_bar0[HDMI_HSR / 4] = HDMI_HSR_HPD;
    mock_bar0[POULSBACK_HDMI_HICR / 4] = HDMI_HPD;
    mock_bar0[POULSBACK_HDMI_HISR / 4] = HDMI_HPD;
    mock_unplugged = true;
    CHECK(mock_irq_handler(16, hdmi) == IRQ_HANDLED && hdmi->hotplug.queued);
    CHECK(!(mock_bar0[POULSBACK_HDMI_HISR / 4] & HDMI_HPD));
    memcpy(bar0_before, mock_bar0, sizeof(mock_bar0));
    mock_run(&hdmi->hotplug);
    CHECK(mock_probes == probes && mock_hpd_events == events && !mock_display_users);
    CHECK(!memcmp(bar0_before, mock_bar0, sizeof(mock_bar0)) && !mock_dev_sections);
    mock_unplugged = false;
    /* Control: the same edge on a bound device probes. */
    mock_bar0[POULSBACK_HDMI_HISR / 4] = HDMI_HPD;
    CHECK(mock_irq_handler(16, hdmi) == IRQ_HANDLED && hdmi->hotplug.queued);
    mock_run(&hdmi->hotplug);
    CHECK(mock_hpd_events == events + 1 && !mock_dev_sections);
    teardown(hdmi);
    mock_hpd_events = mock_probes = 0;
}

/* System sleep with pipe B off: the line quiet and the work stopped, the
 * unit released at the resume, and the reprobe queued. */
static void sleep_resume(void)
{
    struct poulsback_hdmi *hdmi = setup(true);
    mock_bar0[POULSBACK_HDMI_HISR / 4] = HDMI_HPD;
    CHECK(poulsback_hdmi_hotplug(&priv.dev) == 1 && hdmi->hotplug.queued);
    mock_pdev.command = 0x0006;
    mock_pdev.intx_writes = 0;
    poulsback_hdmi_sleep(&priv.dev, true);
    CHECK(hdmi->sleeping && hdmi_held(hdmi) && !hdmi->hotplug.queued);
    /* The line is closed in config space too, for the PCI core's save:
     * its restore brings the word back before interrupts return. */
    CHECK(mock_pdev.command == (0x0006 | PCI_COMMAND_INTX_DISABLE) && mock_pdev.intx_writes == 1);
    /* A unit in a reset that ends (here sleep's) is no held pipe
     * for atomic check. */
    CHECK(!poulsback_hdmi_pipe_held(&crtc.base, &routed));
    CHECK(!mock_bar0[POULSBACK_HDMI_HICR / 4]);
    mock_bar0[POULSBACK_HDMI_HISR / 4] = HDMI_HPD;
    CHECK(!poulsback_hdmi_hotplug(&priv.dev) && !hdmi->hotplug.queued);
    /* A power cut: the firmware's latched enables (HICR 0x1d). The resume
     * clears them before it opens the line again. */
    mock_bar0[POULSBACK_HDMI_HICR / 4] = 0x1d;
    poulsback_hdmi_sleep(&priv.dev, false);
    CHECK(!hdmi->sleeping && !hdmi_held(hdmi) && !mock_bar0[POULSBACK_HDMI_HISR / 4]);
    CHECK(!mock_bar0[POULSBACK_HDMI_HICR / 4] && mock_pdev.command == 0x0006 &&
          mock_pdev.intx_writes == 2);
    /* A line its owner had closed stays closed. */
    mock_pdev.command = 0x0006 | PCI_COMMAND_INTX_DISABLE;
    poulsback_hdmi_sleep(&priv.dev, true);
    poulsback_hdmi_sleep(&priv.dev, false);
    CHECK(mock_pdev.command == (0x0006 | PCI_COMMAND_INTX_DISABLE) && mock_pdev.intx_writes == 2);
    mock_pdev.command = 0x0006;
    poulsback_hdmi_reprobe(&priv.dev);
    CHECK(hdmi->hotplug.queued);
    mock_run(&hdmi->hotplug);
    teardown(hdmi);
    mock_hpd_events = mock_probes = 0;
}

/* DRM 6.1's atomic check of a routed connector's mode (drm_atomic_helper.c
 * mode_valid_path): the encoder's hook, -EINVAL unless MODE_OK. */
static int atomic_mode_valid(struct drm_encoder *encoder, const struct drm_display_mode *mode)
{
    const struct drm_encoder_helper_funcs *f = encoder->helper_private;
    return f->mode_valid && f->mode_valid(encoder, mode) != MODE_OK ? -EINVAL : 0;
}

/* A client's mode that the probed list drops is
 * refused at check, before any register write: the encoder's hook decides both. */
static void user_modes(void)
{
    struct poulsback_hdmi *hdmi = setup(true);
    struct drm_display_mode p30 = mode_720p, fast = mode_720p, interlaced = mode_720p,
                            wide = mode_720p;
    static u32 gpu_before[0x80000 / 4], bar0_before[sizeof(mock_bar0) / 4];
    struct drm_encoder *encoder = &hdmi->encoder.base;
    p30.htotal = p30.crtc_htotal = 3300; /* 1280x720 at 30 Hz: pipe B's total overflows */
    fast.clock = 170000;
    interlaced.flags |= DRM_MODE_FLAG_INTERLACE;
    wide.hdisplay = 2560;
    memcpy(gpu_before, gpu, sizeof(gpu));
    memcpy(bar0_before, mock_bar0, sizeof(mock_bar0));
    CHECK(atomic_mode_valid(encoder, &mode_720p) == 0);
    CHECK(atomic_mode_valid(encoder, &p30) == -EINVAL);
    CHECK(atomic_mode_valid(encoder, &fast) == -EINVAL);
    CHECK(atomic_mode_valid(encoder, &interlaced) == -EINVAL);
    CHECK(atomic_mode_valid(encoder, &wide) == -EINVAL);
    CHECK(encoder->helper_private->mode_valid(encoder, &p30) == MODE_H_ILLEGAL);
    CHECK(!memcmp(gpu_before, gpu, sizeof(gpu)) &&
          !memcmp(bar0_before, mock_bar0, sizeof(mock_bar0)));
    teardown(hdmi);
}

/* An unplug inside the mode set's unit reset (the
 * edge never reaches the work) is found from the level after it; the same
 * level queues nothing. */
static void hpd_in_reset(void)
{
    struct poulsback_hdmi *hdmi = setup(true);
    mock_bar0[HDMI_HSR / 4] = HDMI_HSR_HPD;
    probe(hdmi);
    CHECK(hdmi->connector.base.status == connector_status_connected);
    CHECK(!mode_set(hdmi) && !hdmi->hotplug.queued);
    mock_bar0[HDMI_HSR / 4] = 0;
    CHECK(!mode_set(hdmi) && hdmi->hotplug.queued);
    mock_run(&hdmi->hotplug);
    CHECK(mock_hpd_events == 1 && !hdmi->audio);
    poulsback_hdmi_crtc_dpms(&crtc.base, DRM_MODE_DPMS_OFF);
    teardown(hdmi);
    bases = 0;
    crtc.base.vblank_on = crtc.base.vblank_offs = 0;
    mock_hpd_events = mock_probes = 0;
}

/* A replug on a running output, an HDMI sink for a
 * DVI one and back: the output word's HDMI bit and the InfoFrames follow the
 * new sink before audio. */
static void hdmi_dvi_replug(void)
{
    struct poulsback_hdmi *hdmi = setup(true);
    const u32 hdmi_word = POULSBACK_HDMI_VIDEO_ENABLE | POULSBACK_HDMI_VIDEO_HSYNC_HIGH |
                          POULSBACK_HDMI_VIDEO_VSYNC_HIGH | POULSBACK_HDMI_VIDEO_HDMI;
    mock_bar0[HDMI_HSR / 4] = HDMI_HSR_HPD;
    probe(hdmi);
    CHECK(!mode_set(hdmi) && mock_bar0[HDMI_VIDEO / 4] == hdmi_word && hdmi->audio);
    CHECK(mock_bar0[HDMI_DIP_CTL(HDMI_DIP_AVI) / 4] == 1);
    mock_sink_hdmi = false;
    mock_bar0[POULSBACK_HDMI_HISR / 4] = HDMI_HPD;
    CHECK(poulsback_hdmi_hotplug(&priv.dev) == 1);
    mock_run(&hdmi->hotplug);
    CHECK(mock_bar0[HDMI_VIDEO / 4] == (hdmi_word & ~POULSBACK_HDMI_VIDEO_HDMI));
    CHECK(!mock_bar0[HDMI_DIP_CTL(HDMI_DIP_AVI) / 4] && !mock_bar0[HDMI_DIP_CTL(HDMI_DIP_SPD) / 4]);
    CHECK(!hdmi->audio && !(aud_cntl_st & AUD_ELD_VALID));
    mock_sink_hdmi = true;
    mock_bar0[POULSBACK_HDMI_HISR / 4] = HDMI_HPD;
    CHECK(poulsback_hdmi_hotplug(&priv.dev) == 1);
    mock_run(&hdmi->hotplug);
    mock_run(&hdmi->audio_packets.work);
    CHECK(mock_bar0[HDMI_VIDEO / 4] == hdmi_word && mock_bar0[HDMI_DIP_CTL(HDMI_DIP_AVI) / 4] == 1);
    CHECK(hdmi->audio && aud_cntl_st & AUD_ELD_VALID);
    /* The swap while the output is DPMS-off; the wake's
     * DPMS on (no mode set) writes the DVI word and no InfoFrames. */
    hdmi_encoder_dpms(&hdmi->encoder.base, DRM_MODE_DPMS_OFF);
    mock_sink_hdmi = false;
    mock_bar0[POULSBACK_HDMI_HISR / 4] = HDMI_HPD;
    CHECK(poulsback_hdmi_hotplug(&priv.dev) == 1);
    mock_run(&hdmi->hotplug);
    CHECK(!mock_bar0[HDMI_VIDEO / 4] && !hdmi->audio);
    hdmi_encoder_dpms(&hdmi->encoder.base, DRM_MODE_DPMS_ON);
    CHECK(mock_bar0[HDMI_VIDEO / 4] == (hdmi_word & ~POULSBACK_HDMI_VIDEO_HDMI));
    CHECK(!mock_bar0[HDMI_DIP_CTL(HDMI_DIP_AVI) / 4] && !mock_bar0[HDMI_DIP_CTL(HDMI_DIP_SPD) / 4]);
    CHECK(!hdmi->audio);
    mock_sink_hdmi = true;
    poulsback_hdmi_crtc_dpms(&crtc.base, DRM_MODE_DPMS_OFF);
    teardown(hdmi);
    bases = 0;
    crtc.base.vblank_on = crtc.base.vblank_offs = 0;
    mock_hpd_events = mock_probes = 0;
}

/* The overlay's display island cycle at a master's drop, pipe B off, under
 * master_mutex and the modeset locks: no sync cancel there. A queued work is
 * cancelled; one run meanwhile sees the unit held and takes no display user;
 * the end opens the line with its HPD enable, and the caller's probe after it
 * (once its gate is open) sees the sink, so a plug after the
 * cycle is seen. A work already running (blocked on connection_mutex under
 * the drop) refuses the cycle, with the unit opened again; it completes after
 * the drop. A unit held for the boot is left alone. */
static void island_cycle(void)
{
    struct poulsback_hdmi *hdmi = setup(true);
    mock_bar0[POULSBACK_HDMI_HISR / 4] = HDMI_HPD;
    CHECK(poulsback_hdmi_hotplug(&priv.dev) == 1 && hdmi->hotplug.queued);
    CHECK(poulsback_hdmi_cycle(&priv.dev, true) == 0);
    CHECK(hdmi->sleeping && hdmi_held(hdmi) && !hdmi->hotplug.queued);
    CHECK(!mock_bar0[POULSBACK_HDMI_HICR / 4] && mock_sync_cancel_blocked == 0);
    mock_bar0[POULSBACK_HDMI_HISR / 4] = HDMI_HPD;
    CHECK(!poulsback_hdmi_hotplug(&priv.dev) && !hdmi->hotplug.queued);
    schedule_work(&hdmi->hotplug);
    int users = mock_display_users;
    mock_run(&hdmi->hotplug);
    CHECK(mock_display_users == users && mock_hpd_events == 0);
    CHECK(poulsback_hdmi_cycle(&priv.dev, false) == 0);
    CHECK(!hdmi->sleeping && !hdmi_held(hdmi) && !mock_bar0[POULSBACK_HDMI_HISR / 4]);
    CHECK(mock_bar0[POULSBACK_HDMI_HICR / 4] & HDMI_HPD);
    /* The caller probes once its display gate is open again. */
    CHECK(!hdmi->hotplug.queued);
    poulsback_hdmi_reprobe(&priv.dev);
    CHECK(hdmi->hotplug.queued);
    mock_run(&hdmi->hotplug);
    CHECK(mock_hpd_events == 1);
    /* A plug after the cycle. */
    mock_bar0[POULSBACK_HDMI_HISR / 4] = HDMI_HPD;
    CHECK(poulsback_hdmi_hotplug(&priv.dev) == 1 && hdmi->hotplug.queued);
    mock_run(&hdmi->hotplug);
    CHECK(mock_hpd_events == 2);

    /* A work blocked under the drop's locks. */
    hdmi->hotplug.running = true;
    CHECK(poulsback_hdmi_cycle(&priv.dev, true) == -EBUSY);
    CHECK(mock_sync_cancel_blocked == 0 && !hdmi->sleeping && !hdmi_held(hdmi));
    CHECK(mock_bar0[POULSBACK_HDMI_HICR / 4] & HDMI_HPD);
    poulsback_hdmi_reprobe(&priv.dev); /* the caller's, its gate open */
    hdmi->hotplug.running = false;
    mock_run(&hdmi->hotplug);
    CHECK(mock_hpd_events == 3);
    teardown(hdmi);
    mock_hpd_events = mock_probes = 0;
}

/* The shared line's handler: an I2C bit pending and enabled stays latched for
 * the transfer's poll, its enable masked, and claims the line; a status bit
 * not enabled, a unit in its reset (not read) and an all-ones function leave
 * the line to its other handlers. */
static void irq_cases(void)
{
    struct poulsback_hdmi *hdmi = setup(true);
    u32 *hicr = &mock_bar0[POULSBACK_HDMI_HICR / 4], *hisr = &mock_bar0[POULSBACK_HDMI_HISR / 4];
    unsigned int reads;

    hdmi->i2c_seen = 0;
    *hicr = HDMI_HPD | POULSBACK_HDMI_I2C_DONE;
    *hisr = POULSBACK_HDMI_I2C_DONE;
    CHECK(mock_irq_handler(16, hdmi) == IRQ_HANDLED && hdmi->i2c_seen == POULSBACK_HDMI_I2C_DONE);
    CHECK(*hicr == HDMI_HPD && *hisr == POULSBACK_HDMI_I2C_DONE && !hdmi->hotplug.queued);
    hdmi->i2c_seen = 0;
    CHECK(mock_irq_handler(16, hdmi) == IRQ_NONE && !hdmi->i2c_seen);
    *hisr = HDMI_HPD;
    hdmi->resetting = true;
    reads = mock_bar0_reads;
    CHECK(mock_irq_handler(16, hdmi) == IRQ_NONE && mock_bar0_reads == reads && *hisr == HDMI_HPD);
    hdmi->resetting = false;
    *hicr = *hisr = ~0u;
    CHECK(mock_irq_handler(16, hdmi) == IRQ_NONE && *hisr == ~0u && !hdmi->hotplug.queued);
    *hicr = *hisr = 0;
    teardown(hdmi);
}

/* A DDC transfer through the adapter. The engine's own protocol is hdmi-ddc's. */
static void ddc_transfer(void)
{
    struct poulsback_hdmi *hdmi = setup(true);
    u32 *hicr = &mock_bar0[POULSBACK_HDMI_HICR / 4];
    u8 byte, offset = 0, block[128];
    struct i2c_msg edid[] = {{.addr = 0x50, .len = 1, .buf = &offset},
                             {.addr = 0x50, .flags = I2C_M_RD, .len = 128, .buf = block}};
    struct i2c_msg read = {.addr = 0x50, .flags = I2C_M_RD, .len = 1, .buf = &byte};
    struct i2c_msg ten_bit = {.addr = 0x50, .flags = 0x10, .len = 1, .buf = &byte};
    unsigned int reads;

    mock_gpio[HDMI_GPIO_MUX / 4] = ~0u;
    CHECK(hdmi->ddc.algo->master_xfer(&hdmi->ddc, &ten_bit, 1) == -EOPNOTSUPP);
    CHECK(mock_gpio[HDMI_GPIO_MUX / 4] == (~HDMI_GPIO_MUX_MASK | HDMI_GPIO_MUX_DDC));
    /* An engine that never answers: its enables go, the hotplug's stays. */
    *hicr = HDMI_HPD;
    CHECK(hdmi->ddc.algo->master_xfer(&hdmi->ddc, &read, 1) < 0);
    CHECK(*hicr == HDMI_HPD && !hdmi->i2c_enable && !mock_i2c_users);
    /* An EDID block whose every status bit the interrupt takes first: whole, and the line quiet. */
    ddc_answers = true;
    for (u32 last_full = 0; last_full < 2; last_full++) {
        ddc_last_full = last_full;
        ddc_at = 0;
        memset(block, 0, sizeof(block));
        CHECK(hdmi->ddc.algo->master_xfer(&hdmi->ddc, edid, 2) == 2);
        for (u32 i = 0; i < sizeof(block); i++)
            CHECK(block[i] == i + 1);
        CHECK(ddc_at == sizeof(block) && *hicr == HDMI_HPD && !hdmi->i2c_enable && !mock_i2c_users);
    }
    ddc_answers = false;
    poulsback_hdmi_sleep(&priv.dev, true);
    reads = mock_bar0_reads;
    CHECK(hdmi->ddc.algo->master_xfer(&hdmi->ddc, &read, 1) == -EIO && mock_bar0_reads == reads);
    poulsback_hdmi_sleep(&priv.dev, false);
    teardown(hdmi);
}

static void setup_failures(void)
{
    priv.hdmi = NULL;
    mock_pci_enable_ret = -EIO;
    CHECK(poulsback_hdmi_setup(&priv.dev) == -EIO && !priv.hdmi);
    CHECK(!mock_mapped && !mock_pdev.refs && !mock_pdev.enabled && !mock_allocs);
    mock_pci_enable_ret = 0;
    mock_ioremap_fails = true;
    CHECK(poulsback_hdmi_setup(&priv.dev) == -ENOMEM && !priv.hdmi);
    CHECK(!mock_mapped && !mock_pdev.refs && !mock_pdev.enabled && !mock_allocs);
    mock_ioremap_fails = false;
    mock_i2c_add_ret = -EBUSY;
    CHECK(poulsback_hdmi_setup(&priv.dev) == -EBUSY && !priv.hdmi && !mock_irq_handler);
    CHECK(!mock_mapped && !mock_pdev.refs && !mock_pdev.enabled && !mock_allocs);
    mock_i2c_add_ret = 0;
}

int main(void)
{
    sink_edid.bytes[0] = 0;
    hotplug_before_output();
    pipe_and_plane_order();
    mode_set_audio();
    mode_set_under_audio_lock();
    held_unit(1);
    held_unit(2);
    hotplug_after_unplug();
    sleep_resume();
    island_cycle();
    user_modes();
    hpd_in_reset();
    hdmi_dvi_replug();
    irq_cases();
    ddc_transfer();
    setup_failures();
    shutdown_keeps_ddc();
    printf("hdmi: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
