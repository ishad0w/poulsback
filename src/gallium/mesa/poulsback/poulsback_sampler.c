// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_sampler.h"
#include "poulsback_resource.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "util/list.h"
#include "util/u_inlines.h"
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* Gallium keeps the creating context alive while a state or view lives, so a handle is checked by
 * its bank pointer alone, without a registry. The lists serve only close and destroy. */
struct sampler {
    struct list_head link;
    struct poulsback_sampler_bank *bank;
    struct pipe_sampler_state descriptor;
    unsigned refs;
    bool caller;
};
struct view {
    struct pipe_sampler_view base;
    struct pipe_sampler_view description;
    struct list_head link;
    struct poulsback_sampler_bank *bank;
    struct pipe_resource *resource;
    bool formless; /* no draw takes the view; it is refused there, not here */
};
struct poulsback_sampler_bank {
    struct pipe_context *context;
    struct pipe_screen *screen;
    /* for the views list, since another context's thread may drop a view's last reference */
    pthread_mutex_t lock;
    struct list_head states, views;
    struct sampler *bound[MESA_SHADER_STAGES][PIPE_MAX_SAMPLERS];
    struct view *bound_views[MESA_SHADER_STAGES][PIPE_MAX_SHADER_SAMPLER_VIEWS];
    uint32_t binds;
    bool closing;
};
static struct sampler *own_state(const struct poulsback_sampler_bank *b, void *handle)
{
    struct sampler *s = handle;
    return s && s->bank == b ? s : NULL;
}
static struct view *own_view(const struct poulsback_sampler_bank *b,
                             struct pipe_sampler_view *handle)
{
    struct view *v = (struct view *)handle;
    return v && v->bank == b ? v : NULL;
}
static void release_state(struct sampler *s)
{
    if (!s || --s->refs)
        return;
    list_del(&s->link);
    free(s);
}
static void release_view(struct view *v)
{
    pthread_mutex_lock(&v->bank->lock);
    list_del(&v->link);
    pthread_mutex_unlock(&v->bank->lock);
    pipe_resource_reference(&v->resource, NULL);
    free(v);
}
static void view_reference(struct view **dst, struct view *src)
{
    struct view *old = *dst;
    if (pipe_reference_described_nonatomic(old ? &old->base.reference : NULL,
                                           src ? &src->base.reference : NULL,
                                           (debug_reference_descriptor)debug_describe_sampler_view))
        release_view(old);
    *dst = src;
}
static bool stage_valid(mesa_shader_stage stage)
{
    return (unsigned)stage < MESA_SHADER_STAGES;
}
static bool stage_supported(mesa_shader_stage stage)
{
    return stage == MESA_SHADER_VERTEX || stage == MESA_SHADER_FRAGMENT;
}
int poulsback_sampler_bank_create(struct pipe_context *p, struct poulsback_sampler_bank **out)
{
    struct poulsback_sampler_bank *b;
    if (!p || !p->screen || !out || *out)
        return -EINVAL;
    b = calloc(1, sizeof(*b));
    if (!b)
        return -ENOMEM;
    if (pthread_mutex_init(&b->lock, NULL)) {
        free(b);
        return -ENOMEM;
    }
    list_inithead(&b->states);
    list_inithead(&b->views);
    b->context = p;
    b->screen = p->screen;
    *out = b;
    return 0;
}
/* Whether a view is referenced beyond its bindings; the bank's lock is held. */
static bool external_views(struct poulsback_sampler_bank *b)
{
    list_for_each_entry(struct view, v, &b->views, link)
    {
        unsigned bound = 0;
        for (unsigned stage = 0; stage < MESA_SHADER_STAGES; stage++)
            for (unsigned slot = 0; slot < PIPE_MAX_SHADER_SAMPLER_VIEWS; slot++)
                bound += b->bound_views[stage][slot] == v;
        if (v->base.reference.count != (int)bound)
            return true;
    }
    return false;
}
int poulsback_sampler_bank_close(struct poulsback_sampler_bank *b)
{
    int ret;
    if (!b)
        return -EINVAL;
    b->closing = true;
    pthread_mutex_lock(&b->lock);
    ret = external_views(b) ? -EBUSY : 0;
    pthread_mutex_unlock(&b->lock);
    return ret;
}
int poulsback_sampler_bank_destroy(struct poulsback_sampler_bank *b)
{
    bool external;
    if (!b || !b->closing)
        return -EBUSY;
    pthread_mutex_lock(&b->lock);
    external = external_views(b);
    pthread_mutex_unlock(&b->lock);
    if (external)
        return -EBUSY;
    for (unsigned stage = 0; stage < MESA_SHADER_STAGES; stage++)
        for (unsigned slot = 0; slot < PIPE_MAX_SHADER_SAMPLER_VIEWS; slot++)
            view_reference(&b->bound_views[stage][slot], NULL);
    list_for_each_entry_safe(struct view, v, &b->views, link) release_view(v);
    list_for_each_entry_safe(struct sampler, s, &b->states, link) free(s);
    pthread_mutex_destroy(&b->lock);
    free(b);
    return 0;
}
/* GL passes any LOD values, MAX_LOD below MIN_LOD and infinities too; the texture words clamp
 * them. */
static bool descriptor_valid(const struct pipe_sampler_state *s)
{
    return s && s->min_mip_filter <= PIPE_TEX_MIPFILTER_NONE &&
           s->reduction_mode <= PIPE_TEX_REDUCTION_MAX && !s->pad;
}
int poulsback_sampler_state_create(struct poulsback_sampler_bank *key,
                                   const struct pipe_sampler_state *descriptor, void **out)
{
    struct sampler *s;
    if (!out || *out || !descriptor_valid(descriptor))
        return -EINVAL;
    s = calloc(1, sizeof(*s));
    if (!s)
        return -ENOMEM;
    memcpy(&s->descriptor, descriptor, sizeof(s->descriptor));
    s->caller = true;
    s->refs = 1;
    if (!key || key->closing) {
        free(s);
        return key ? -EBUSY : -EINVAL;
    }
    s->bank = key;
    list_addtail(&s->link, &key->states);
    *out = s;
    return 0;
}
int poulsback_sampler_state_delete(struct poulsback_sampler_bank *key, void *handle)
{
    struct sampler *s = own_state(key, handle);
    if (!s || !s->caller)
        return -EINVAL;
    s->caller = false;
    release_state(s);
    return 0;
}
/* -EINVAL for a stage or range out of bounds, then -EBUSY for a closed or missing bank. TRAILING
 * slots after COUNT are cleared. */
static int bind_refusal(const struct poulsback_sampler_bank *b, mesa_shader_stage stage,
                        unsigned limit, unsigned start, unsigned count, unsigned trailing)
{
    if (!stage_valid(stage) || start > limit || count > limit - start ||
        trailing > limit - start - count)
        return -EINVAL;
    return !b || b->closing ? -EBUSY : 0;
}
static int states_incoming(const struct poulsback_sampler_bank *b, mesa_shader_stage stage,
                           unsigned start, unsigned count, void **handles,
                           struct sampler *incoming[PIPE_MAX_SAMPLERS])
{
    int ret;
    if ((ret = bind_refusal(b, stage, PIPE_MAX_SAMPLERS, start, count, 0)))
        return ret;
    for (unsigned i = 0; i < count; i++)
        if (handles && handles[i]) {
            incoming[i] = own_state(b, handles[i]);
            if (!stage_supported(stage) || !incoming[i] || !incoming[i]->caller)
                return -EINVAL;
        }
    return 0;
}
bool poulsback_sampler_states_unchanged(const struct poulsback_sampler_bank *b,
                                        mesa_shader_stage stage, unsigned start, unsigned count,
                                        void **handles)
{
    struct sampler *incoming[PIPE_MAX_SAMPLERS] = {0};
    return !states_incoming(b, stage, start, count, handles, incoming) &&
           !memcmp(&b->bound[stage][start], incoming, count * sizeof(incoming[0]));
}
int poulsback_sampler_states_bind(struct poulsback_sampler_bank *b, mesa_shader_stage stage,
                                  unsigned start, unsigned count, void **handles)
{
    struct sampler *incoming[PIPE_MAX_SAMPLERS] = {0};
    int ret = states_incoming(b, stage, start, count, handles, incoming);
    if (ret)
        return ret;
    if (!memcmp(&b->bound[stage][start], incoming, count * sizeof(incoming[0])))
        return 0; /* the fragment unit cache keeps its words */
    for (unsigned i = 0; i < count; i++)
        if (incoming[i])
            incoming[i]->refs++;
    for (unsigned i = 0; i < count; i++) {
        struct sampler *old = b->bound[stage][start + i];
        b->bound[stage][start + i] = incoming[i];
        release_state(old);
    }
    b->binds++;
    return 0;
}
uint32_t poulsback_sampler_bank_binds(const struct poulsback_sampler_bank *b)
{
    return b->binds;
}
int poulsback_sampler_view_create(struct poulsback_sampler_bank *key, struct pipe_resource *r,
                                  const struct pipe_sampler_view *t, struct pipe_sampler_view **out)
{
    struct poulsback_depth_capture_description depth;
    uint32_t stride;
    uint64_t bytes;
    bool laid_out, planes, formless;
    int ret;
    if (!t || !r || !out || *out)
        return -EINVAL;
    /* a texture in EMGD's layouts: any of its levels, every face; a stride image or a depth
     * attachment's planes: its one level */
    laid_out = !poulsback_resource_texture(r, NULL);
    planes = !laid_out && !poulsback_resource_depth_capture_description(r, &depth);
    /* st spells a whole volume's layers 0..0, util_blitter 0..depth-1 of its one level, and
     * u_sampler_view_default_template 0..depth-1 of level 0 for any level range. All read the same
     * 3D image. */
    const bool whole_volume =
        r->target == PIPE_TEXTURE_3D && t->u.tex.first_level <= r->last_level &&
        (t->u.tex.last_layer == u_minify(r->depth0, t->u.tex.first_level) - 1u ||
         t->u.tex.last_layer == r->depth0 - 1u);
    /* Such a view is made all the same: only its draws are skipped. */
    formless =
        t->target != r->target || !poulsback_sampler_view_compatible(r->format, t->format) ||
        t->astc_decode_format || t->is_tex2d_from_buf || t->u.tex.first_layer ||
        (t->u.tex.last_layer != (r->target == PIPE_TEXTURE_CUBE ? 5u : 0u) && !whole_volume) ||
        (laid_out
             ? t->u.tex.first_level > t->u.tex.last_level || t->u.tex.last_level > r->last_level
             : (r->target != PIPE_TEXTURE_2D && r->target != PIPE_TEXTURE_RECT &&
                r->target != PIPE_TEXTURE_1D) ||
                   t->u.tex.first_level || t->u.tex.last_level) ||
        t->u.tex.min_lod_clamp != 0 || t->swizzle_r > PIPE_SWIZZLE_1 ||
        t->swizzle_g > PIPE_SWIZZLE_1 || t->swizzle_b > PIPE_SWIZZLE_1 ||
        t->swizzle_a > PIPE_SWIZZLE_1;
    ret = laid_out || planes || formless ? 0 : poulsback_resource_layout(r, &stride, &bytes);
    if (ret)
        return ret;
    if (!laid_out && !planes && !formless && (!stride || !bytes))
        return -EPROTO;
    struct view *v = calloc(1, sizeof(*v));
    if (!v)
        return -ENOMEM;
    struct poulsback_sampler_bank *b = key;
    if (!b || b->closing || b->screen != r->screen) {
        free(v);
        return -EINVAL;
    }
    v->base = *t;
    v->base.context = b->context;
    pipe_reference_init(&v->base.reference, 1);
    pipe_resource_reference(&v->resource, r);
    v->base.texture = v->resource;
    v->formless = formless;
    memcpy(&v->description, &v->base, sizeof(v->description));
    v->bank = b;
    pthread_mutex_lock(&b->lock);
    list_addtail(&v->link, &b->views);
    pthread_mutex_unlock(&b->lock);
    *out = &v->base;
    return 0;
}
static int views_incoming(const struct poulsback_sampler_bank *b, mesa_shader_stage stage,
                          unsigned start, unsigned count, unsigned trailing,
                          struct pipe_sampler_view **views,
                          struct view *incoming[PIPE_MAX_SHADER_SAMPLER_VIEWS])
{
    int ret;
    if ((ret = bind_refusal(b, stage, PIPE_MAX_SHADER_SAMPLER_VIEWS, start, count, trailing)))
        return ret;
    for (unsigned i = 0; i < count; i++)
        if (views && views[i]) {
            incoming[i] = own_view(b, views[i]);
            if (!incoming[i] || !stage_supported(stage))
                return -EINVAL;
        }
    return 0;
}
static bool views_same(const struct poulsback_sampler_bank *b, mesa_shader_stage stage,
                       unsigned start, unsigned count, unsigned trailing,
                       struct view *const incoming[PIPE_MAX_SHADER_SAMPLER_VIEWS])
{
    bool same = !memcmp(&b->bound_views[stage][start], incoming, count * sizeof(incoming[0]));
    for (unsigned i = count; same && i < count + trailing; i++)
        same = !b->bound_views[stage][start + i];
    return same;
}
bool poulsback_sampler_views_unchanged(const struct poulsback_sampler_bank *b,
                                       mesa_shader_stage stage, unsigned start, unsigned count,
                                       unsigned trailing, struct pipe_sampler_view **views)
{
    struct view *incoming[PIPE_MAX_SHADER_SAMPLER_VIEWS] = {0};
    return !views_incoming(b, stage, start, count, trailing, views, incoming) &&
           views_same(b, stage, start, count, trailing, incoming);
}
int poulsback_sampler_views_bind(struct poulsback_sampler_bank *b, mesa_shader_stage stage,
                                 unsigned start, unsigned count, unsigned trailing,
                                 struct pipe_sampler_view **views)
{
    struct view *incoming[PIPE_MAX_SHADER_SAMPLER_VIEWS] = {0};
    int ret = views_incoming(b, stage, start, count, trailing, views, incoming);
    if (ret)
        return ret;
    if (views_same(b, stage, start, count, trailing, incoming))
        return 0; /* the fragment unit cache keeps its words */
    for (unsigned i = 0; i < count; i++)
        if (incoming[i]) {
            struct view *temporary = NULL;
            view_reference(&temporary, incoming[i]);
        }
    for (unsigned i = 0; i < count + trailing; i++) {
        struct view **slot = &b->bound_views[stage][start + i];
        view_reference(slot, NULL);
        *slot = i < count ? incoming[i] : NULL; /* the slot takes the temporary's reference */
    }
    b->binds++;
    return 0;
}
int poulsback_sampler_view_destroy(struct pipe_context *current, struct pipe_sampler_view *handle)
{
    struct view *v = (struct view *)handle;
    if (!v || !current || current->screen != v->bank->screen || v->base.reference.count)
        return -EINVAL;
    release_view(v);
    return 0;
}
static int sampler_binding_fill(struct poulsback_sampler_bank *b, mesa_shader_stage stage,
                                unsigned unit, struct poulsback_sampler_binding *out, bool ref)
{
    const struct sampler *s;
    const struct view *v;
    const struct pipe_sampler_view *d;
    if (!b || b->closing || !out || !stage_supported(stage) || unit >= PIPE_MAX_SAMPLERS ||
        unit >= PIPE_MAX_SHADER_SAMPLER_VIEWS)
        return -EINVAL;
    s = b->bound[stage][unit];
    v = b->bound_views[stage][unit];
    if (!s || !v || !v->resource)
        return -ENOENT;
    d = &v->description;
    *out =
        (struct poulsback_sampler_binding){s->descriptor,
                                           unit,
                                           unit,
                                           d->target,
                                           v->formless ? PIPE_FORMAT_NONE : d->format,
                                           {d->swizzle_r, d->swizzle_g, d->swizzle_b, d->swizzle_a},
                                           d->u.tex.first_level,
                                           d->u.tex.last_level,
                                           d->u.tex.first_layer,
                                           d->u.tex.last_layer,
                                           NULL};
    if (ref)
        pipe_resource_reference(&out->resource, v->resource);
    else
        out->resource = v->resource;
    return 0;
}
int poulsback_sampler_binding(struct poulsback_sampler_bank *b, mesa_shader_stage stage,
                              unsigned unit, struct poulsback_sampler_binding *out)
{
    return sampler_binding_fill(b, stage, unit, out, true);
}
int poulsback_sampler_binding_peek(struct poulsback_sampler_bank *b, mesa_shader_stage stage,
                                   unsigned unit, struct poulsback_sampler_binding *out)
{
    return sampler_binding_fill(b, stage, unit, out, false);
}
bool poulsback_sampler_bank_samples(const struct poulsback_sampler_bank *b,
                                    const struct pipe_resource *r)
{
    for (unsigned stage = 0; b && r && stage < MESA_SHADER_STAGES; stage++)
        for (unsigned u = 0; u < PIPE_MAX_SHADER_SAMPLER_VIEWS; u++)
            if (b->bound_views[stage][u] && b->bound_views[stage][u]->base.texture == r)
                return true;
    return false;
}
unsigned poulsback_sampler_fragment_bound(struct poulsback_sampler_bank *b,
                                          void *states[PIPE_MAX_SAMPLERS],
                                          struct pipe_sampler_view *views[PIPE_MAX_SAMPLERS])
{
    unsigned n = 0;
    for (unsigned u = 0; u < PIPE_MAX_SAMPLERS; u++) {
        struct view *v = b && !b->closing ? b->bound_views[MESA_SHADER_FRAGMENT][u] : NULL;
        states[u] = b && !b->closing ? b->bound[MESA_SHADER_FRAGMENT][u] : NULL;
        views[u] = v ? &v->base : NULL;
        if (states[u] || views[u])
            n = u + 1;
    }
    return n;
}
