// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The open frame's room for a new texture (poulsback_context_textures.c, included for it): its
 * texture holds, and the bytes of textures the application deleted while the frame samples them,
 * which stay charged against the kernel's BO budget until the frame's job completes. Past
 * 32 MiB of them a new texture ends a frame that has draws; a texture the
 * frame already holds,
 * a frame without draws and a mipmap pass are never ended for it; a capture is adopted on its
 * slots alone. Each miss is counted by its cause, and an operation of every advertised unit with
 * a target load in each attempt fits its capture and an ended frame. Two contexts that share
 * images find each one their own frame holds, and no other, through renamed storage, reused
 * addresses and frames that end within a draw. The frame's draws and the images' sizes are this fixture's. A volume slice's target in a mixed framebuffer
 * (place_of). No GPU, GL or device.
 *
 * usage: poulsback-frame-textures */
#define poulsback_ws_render_draws fixture_render_draws
#define poulsback_ws_image_retained fixture_image_retained
#define poulsback_metrics_texture_room fixture_texture_room
#define poulsback_surface_mixed fixture_surface_mixed
#define poulsback_ws_image_unref fixture_image_unref
#define poulsback_ws_depth_unref fixture_depth_unref
#include "poulsback_context_textures.c"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

enum { TEXTURES = POULSBACK_CONTEXT_FRAME_TEXTURES + 4, MIB = 1 << 20 };
static uint32_t draws;
static uint64_t image_bytes = 4u * MIB;
static struct pipe_resource resource[TEXTURES];
/* each texture's image: an address of its own, as far from the next as two allocations at least
 * are. An image and the depth at its address share a place in frame_texture_at, no two images do */
static _Alignas(4096) char image_storage[TEXTURES][16];
static struct poulsback_ws_image *image(unsigned i)
{
    return (struct poulsback_ws_image *)(void *)&image_storage[i];
}

/* the room misses counted: holds taken, deleted bytes */
static unsigned missed[2];
void fixture_texture_room(bool deleted)
{
    missed[deleted]++;
}
/* the counted miss since the last call: 0 none, 1 holds, 2 deleted bytes */
static unsigned miss(void)
{
    const unsigned m = missed[0] ? 1u : missed[1] ? 2u : 0u;
    CHECK(missed[0] + missed[1] <= 1u);
    missed[0] = missed[1] = 0;
    return m;
}

uint32_t fixture_render_draws(struct poulsback_ws_render *r)
{
    (void)r;
    return draws;
}
/* each image holds IMAGE_BYTES: 4 MiB, a 1024 x 1024 RGBA8 texture, unless a case says otherwise */
uint64_t fixture_image_retained(const struct poulsback_ws_image *i)
{
    CHECK((const char *)i >= image_storage[0] && (const char *)i < image_storage[TEXTURES]);
    return image_bytes;
}

/* the references dropped since the fixture last cleared them */
static unsigned dropped;
int fixture_image_unref(struct poulsback_ws_image *i)
{
    CHECK(i);
    dropped++;
    return 0;
}
int fixture_depth_unref(struct poulsback_ws_depth *d)
{
    CHECK(d);
    dropped++;
    return 0;
}

/* The frame holds textures 0..COUNT-1; the first DELETED of them only the frame references. */
static void frame(struct poulsback_context *c, unsigned count, unsigned deleted)
{
    c->frame_texture_count = count;
    for (unsigned i = 0; i < TEXTURES; i++)
        pipe_reference_init(&resource[i].reference, i < deleted ? 1 : 2);
    for (unsigned i = 0; i < count; i++) {
        c->frame_texture[i] = &resource[i];
        c->frame_image[i] = image(i);
        c->frame_depth[i] = NULL;
    }
}
static struct poulsback_texture_capture capture(unsigned i)
{
    struct poulsback_texture_capture cap = {.count = 1};
    cap.resource[0] = &resource[i];
    cap.image[0] = image(i);
    return cap;
}

/* the framebuffer's mixed form, as a case sets it (poulsback_surface_mixed) */
static enum poulsback_mixed_framebuffer mixed_form;
enum poulsback_mixed_framebuffer fixture_surface_mixed(const struct pipe_framebuffer_state *fb)
{
    (void)fb;
    return mixed_form;
}
/* A BGRA8 or BGRX8 volume slice's target (place_of): its staging image of the framebuffer's size, rows of
 * its 128-byte pitch, the level's size unless the framebuffer is mixed, then any area of it; the
 * depth keeps its own pitch when a width differs. */
static void volume_slices(void)
{
    static const struct {
        unsigned level, width, height;
        enum poulsback_mixed_framebuffer mixed;
        int result;
    } cases[] = {
        {0, 120, 100, POULSBACK_MIXED_NONE, 0},
        {0, 87, 61, POULSBACK_MIXED_AXES, 0},
        {0, 120, 61, POULSBACK_MIXED_HEIGHT, 0},
        {0, 87, 61, POULSBACK_MIXED_NONE, -EOPNOTSUPP},
        {1, 60, 50, POULSBACK_MIXED_NONE, 0},
        {1, 40, 30, POULSBACK_MIXED_AXES, 0},
        {1, 40, 50, POULSBACK_MIXED_NONE, -EOPNOTSUPP},
    };
    struct pipe_resource volume = {.target = PIPE_TEXTURE_3D,
                                   .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                   .width0 = 120,
                                   .height0 = 100,
                                   .depth0 = 8,
                                   .last_level = 1};
    struct pipe_resource depth = {.target = PIPE_TEXTURE_2D, .width0 = 175, .height0 = 163};
    static struct poulsback_context c;
    /* B8G8R8X8 slices take the same BGRA8 staging route, and so do the sRGB twins; 16-bit and
     * 1-byte formats have none */
    CHECK(poulsback_surface_slice_format(PIPE_FORMAT_B8G8R8A8_UNORM) &&
          poulsback_surface_slice_format(PIPE_FORMAT_B8G8R8X8_UNORM) &&
          poulsback_surface_slice_format(PIPE_FORMAT_B8G8R8A8_SRGB) &&
          poulsback_surface_slice_format(PIPE_FORMAT_B8G8R8X8_SRGB) &&
          !poulsback_surface_slice_format(PIPE_FORMAT_B5G6R5_UNORM) &&
          !poulsback_surface_slice_format(PIPE_FORMAT_A8_UNORM) &&
          !poulsback_surface_slice_format(PIPE_FORMAT_R8G8B8A8_UNORM));
    for (unsigned n = 0; n < 2u * sizeof(cases) / sizeof(cases[0]); n++) {
        const unsigned i = n % (sizeof(cases) / sizeof(cases[0]));
        volume.format = n < sizeof(cases) / sizeof(cases[0]) ? PIPE_FORMAT_B8G8R8A8_UNORM
                                                             : PIPE_FORMAT_B8G8R8X8_UNORM;
        const struct pipe_framebuffer_state fb = {
            .width = cases[i].width,
            .height = cases[i].height,
            .nr_cbufs = 1,
            .cbufs = {{.texture = &volume,
                       .format = volume.format,
                       .level = cases[i].level,
                       .first_layer = 3,
                       .last_layer = 3}},
            .zsbuf = {.texture = &depth, .format = PIPE_FORMAT_Z24_UNORM_S8_UINT}};
        struct poulsback_ws_target place = {0};
        mixed_form = cases[i].mixed;
        CHECK(place_of(&c, &fb, &place) == cases[i].result);
        if (cases[i].result)
            continue;
        const uint32_t stride = (4u * cases[i].width + 127u) & ~127u;
        CHECK(place.stride == stride && place.span == (uint64_t)stride * cases[i].height &&
              !place.offset && !place.twiddled && !place.level_width &&
              place.mixed == (cases[i].mixed != POULSBACK_MIXED_NONE) &&
              place.mixed_pitch == (cases[i].mixed == POULSBACK_MIXED_AXES));
    }
    mixed_form = POULSBACK_MIXED_NONE;
    puts("volume slices (BGRA8 and BGRX8): a mixed framebuffer's area in staging of its size, "
         "depth pitch when wider");
}

/* One operation of context K: the objects of PICK[0..N), an image below TEXTURES and else the depth
 * object at the same address, each with a resource of its own choice (renamed storage keeps the
 * resource, a reused address does not). HELD is the model: what K's open frame holds. ENDS: the
 * frame ends between the check for room and the adoption. */
static void operation(struct poulsback_context *c, bool held[2 * TEXTURES], const unsigned *pick,
                      unsigned n, unsigned first_resource, bool ends)
{
    struct poulsback_texture_capture cap = {0};
    for (unsigned i = 0; i < n; i++) {
        const bool is_depth = pick[i] >= TEXTURES;
        void *const object = &image_storage[pick[i] % TEXTURES];
        CHECK(capture_hold(&cap, &resource[(first_resource + i) % TEXTURES],
                           is_depth ? NULL : object, is_depth ? object : NULL, false, 0));
    }
    if (ends || !poulsback_context_texture_capture_room(c, &cap)) {
        CHECK(!poulsback_context_textures_release(c));
        memset(held, 0, 2 * TEXTURES * sizeof(*held));
        CHECK(poulsback_context_texture_capture_room(c, &cap));
    }
    unsigned added = 0, distinct = cap.count;
    for (unsigned i = 0; i < n; i++)
        added += !held[pick[i]], held[pick[i]] = true;
    const uint32_t count = c->frame_texture_count;
    dropped = 0;
    CHECK(!poulsback_context_texture_capture_adopt(c, &cap) && !cap.count);
    CHECK(c->frame_texture_count == count + added && dropped == distinct - added);
}
/* every object the frame holds is in its lists once, and no other is found */
static void holds_exactly(const struct poulsback_context *c, const bool held[2 * TEXTURES])
{
    for (unsigned o = 0; o < 2u * TEXTURES; o++) {
        void *const object = &image_storage[o % TEXTURES];
        struct poulsback_ws_image *const image_of = o < TEXTURES ? object : NULL;
        struct poulsback_ws_depth *const depth_of = o < TEXTURES ? NULL : object;
        unsigned times = 0;
        for (uint32_t i = 0; i < c->frame_texture_count; i++)
            times += c->frame_image[i] == image_of && c->frame_depth[i] == depth_of;
        CHECK(times == held[o]);
        CHECK((frame_held_at(c, image_of, depth_of) < c->frame_texture_count) == held[o]);
    }
}
/* The place kept for an object: read before any search, and worth nothing past the frame's count. C's
 * frame is empty before and after. */
static void place_kept(struct poulsback_context *c, bool held[2 * TEXTURES])
{
    const unsigned full = POULSBACK_CONTEXT_FRAME_TEXTURES, again = full - 6u;
    for (unsigned i = 0; i < full; i++)
        operation(c, held, &i, 1, i, false);
    CHECK(c->frame_texture_count == full);
    /* named twice, the kept place answers and not the first one */
    c->frame_image[0] = c->frame_image[7];
    CHECK(frame_held_at(c, image(7), NULL) == 7);
    c->frame_image[0] = image(0);
    /* the next frame holds six fewer: those are in the lists behind its count, and have places */
    CHECK(!poulsback_context_textures_release(c));
    memset(held, 0, 2 * TEXTURES * sizeof(*held));
    for (unsigned i = 0; i < again; i++)
        operation(c, held, &i, 1, i, false);
    holds_exactly(c, held);
    /* they and one more are seven new ones, one more than there is room for */
    struct poulsback_texture_capture cap = {0};
    for (unsigned i = again; i <= full; i++)
        CHECK(capture_hold(&cap, &resource[i], image(i), NULL, false, 0));
    CHECK(!poulsback_context_texture_capture_room(c, &cap) && miss() == 1u);
    CHECK(poulsback_context_texture_capture_adopt(c, &cap) == -ENOSPC && cap.count == 7 &&
          c->frame_texture_count == again);
    CHECK(!poulsback_context_texture_capture_release(&cap));
    CHECK(!poulsback_context_textures_release(c));
    memset(held, 0, 2 * TEXTURES * sizeof(*held));
}
static void shared_holds(void)
{
    static struct poulsback_context c[2];
    static bool held[2][2 * TEXTURES];
    uint32_t random = 1;
    draws = 1;
    for (unsigned i = 0; i < TEXTURES; i++)
        pipe_reference_init(&resource[i].reference, 1000);
    /* the same image in both frames, then the first frame ends: the other still holds it, and the
     * ended one's next frame does not until it samples it again */
    const unsigned one = 5;
    operation(&c[0], held[0], &one, 1, 0, false);
    operation(&c[1], held[1], &one, 1, 1, false);
    operation(&c[0], held[0], &one, 1, 2, false);
    CHECK(c[1].frame_texture_at[hold_slot(image(one), NULL)] == 0);
    CHECK(!poulsback_context_textures_release(&c[0]));
    held[0][one] = false;
    holds_exactly(&c[0], held[0]);
    holds_exactly(&c[1], held[1]);
    place_kept(&c[0], held[0]);
    for (unsigned step = 0; step < 4000; step++) {
        unsigned pick[4];
        random = random * 1103515245u + 12345u;
        const unsigned k = random >> 30u, n = 1u + (random >> 16u) % 4u;
        /* the first half stays within few objects, the second fills whole frames */
        const unsigned objects = step < 2000 ? 12u : 2u * TEXTURES;
        for (unsigned i = 0; i < n; i++) {
            random = random * 1103515245u + 12345u;
            pick[i] = (random >> 16u) % objects;
            /* the operation's objects are distinct: capture_hold drops a second reference */
            for (unsigned j = 0; j < i; j++)
                if (pick[j] == pick[i])
                    pick[i] = (pick[i] + 1u) % objects, j = UINT_MAX;
        }
        operation(&c[k & 1u], held[k & 1u], pick, n, random >> 8u, !(step % 37u));
        holds_exactly(&c[0], held[0]);
        holds_exactly(&c[1], held[1]);
    }
    for (unsigned k = 0; k < 2; k++)
        CHECK(!poulsback_context_textures_release(&c[k]));
    for (unsigned i = 0; i < TEXTURES; i++)
        CHECK(resource[i].reference.count == 1000);
    missed[0] = missed[1] = 0;
    puts("frame textures: two contexts sharing images hold each their own");
}

int main(void)
{
    volume_slices();
    shared_holds();
    static struct poulsback_context c;
    struct poulsback_mipmap_pass pass = {0};
    struct poulsback_texture_capture cap = capture(TEXTURES - 3);
    draws = 1;
    /* live textures are charged whether or not the frame ends: no bound */
    frame(&c, POULSBACK_CONTEXT_FRAME_TEXTURES - 1, 0);
    CHECK(poulsback_context_texture_capture_room(&c, &cap) && !miss());
    /* 32 MiB deleted is still room; 36 MiB ends the frame before a new texture */
    frame(&c, 9, 8);
    CHECK(poulsback_context_texture_capture_room(&c, &cap));
    frame(&c, 9, 9);
    CHECK(!poulsback_context_texture_capture_room(&c, &cap) && miss() == 2u);
    /* one slot remains after filling the rest with deleted 4 KiB textures */
    frame(&c, POULSBACK_CONTEXT_FRAME_TEXTURES - 1, POULSBACK_CONTEXT_FRAME_TEXTURES - 1);
    image_bytes = 4096;
    CHECK(poulsback_context_texture_capture_room(&c, &cap));
    image_bytes = 4u * MIB;
    frame(&c, 9, 9);
    /* a texture the frame holds adds nothing */
    struct poulsback_texture_capture held = capture(3);
    CHECK(poulsback_context_texture_capture_room(&c, &held));
    /* a frame that cannot end keeps its textures: no draws, a mipmap pass */
    draws = 0;
    CHECK(poulsback_context_texture_capture_room(&c, &cap));
    draws = 1;
    c.mipmap_pass = &pass;
    CHECK(poulsback_context_texture_capture_room(&c, &cap));
    c.mipmap_pass = NULL;
    /* the frame hold limit applies even without draws */
    frame(&c, POULSBACK_CONTEXT_FRAME_TEXTURES, 0);
    CHECK(!poulsback_context_texture_capture_room(&c, &cap) && miss() == 1u);
    draws = 0;
    CHECK(!poulsback_context_texture_capture_room(&c, &cap) && miss() == 1u);
    draws = 1;
    /* An operation of every advertised unit and a target load in each attempt: its capture holds
     * them all, a frame one hold short of them has no room, and the ended frame has. */
    struct poulsback_texture_capture whole = {0};
    const unsigned units = POULSBACK_FRAME_FRAGMENT_TEXTURES + SGX535_VERTEX_SAMPLERS + 2u;
    frame(&c, POULSBACK_CONTEXT_FRAME_TEXTURES - units + 1u, 0);
    for (unsigned i = TEXTURES - units; i < TEXTURES; i++)
        CHECK(capture_hold(&whole, &resource[i], image(i), NULL, false, 0));
    CHECK(whole.count == units);
    CHECK(!poulsback_context_texture_capture_room(&c, &whole) && miss() == 1u);
    c.frame_texture_count = 0;
    CHECK(poulsback_context_texture_capture_room(&c, &whole) && !miss());
    for (unsigned i = 0; i < units; i++)
        pipe_resource_reference(&whole.resource[i], NULL);
    /* adoption takes the slots alone: a release after the operation's check refuses nothing */
    frame(&c, 9, 9);
    pipe_reference_init(&resource[TEXTURES - 3].reference, 2);
    CHECK(!poulsback_context_texture_capture_adopt(&c, &cap));
    CHECK(c.frame_texture_count == 10 && c.frame_texture[9] == &resource[TEXTURES - 3] &&
          c.frame_image[9] == image(TEXTURES - 3) && !cap.count && !cap.resource[0]);
    frame(&c, POULSBACK_CONTEXT_FRAME_TEXTURES, 0);
    cap = capture(TEXTURES - 2);
    CHECK(poulsback_context_texture_capture_adopt(&c, &cap) == -ENOSPC && cap.count == 1);
    c.frame_texture_count = 0;
    printf("frame textures: %u holds, deleted textures checked at 32 MiB\n",
           POULSBACK_CONTEXT_FRAME_TEXTURES);
    return 0;
}
