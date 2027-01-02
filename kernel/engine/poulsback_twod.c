// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include "poulsback_twod.h"
#include "poulsback_vm_layout.h"

/* The UAPI's stated surface limits are the encoder's (HW-2D-002). */
_Static_assert(POULSBACK_2D_MAX_STRIDE ==
		       (SGX535_2D_RASTER_MAX_STRIDE & ~(POULSBACK_2D_STRIDE_ALIGN - 1U)),
	       "SUBMIT_2D's stride limit");

/* Surface i as the encoder sees it. The list index stands for the BO's identity: SUBMIT_2D refuses
 * an object listed twice at its reservation lock, before the job is queued. */
static enum poulsback_twod_status surface(const struct poulsback_bo_span *bos,
					  poulsback_u32 bo_count,
					  const struct poulsback_2d_surface *s, poulsback_u64 base,
					  struct sgx535_2d_raster_surface *out)
{
	static const enum sgx535_2d_raster_format formats[] = {
		[POULSBACK_2D_ARGB8888] = SGX535_2D_RASTER_ARGB8888,
		[POULSBACK_2D_XRGB8888] = SGX535_2D_RASTER_XRGB8888,
		[POULSBACK_2D_RGB565] = SGX535_2D_RASTER_RGB565,
	};
	if (s->bo >= bo_count || s->reserved[0] || s->reserved[1] || !s->format ||
	    s->format > POULSBACK_2D_RGB565 || s->offset >= bos[s->bo].size)
		return POULSBACK_TWOD_INVALID;
	*out = (struct sgx535_2d_raster_surface){
		.storage_id = s->bo + 1ULL,
		.offset_bytes = bos[s->bo].va - base + s->offset,
		.allocation_bytes = bos[s->bo].size - s->offset,
		.width = s->width,
		.height = s->height,
		.stride_bytes = s->stride,
		.format = formats[s->format],
	};
	return POULSBACK_TWOD_OK;
}

static enum poulsback_twod_status status(enum sgx535_2d_raster_status s)
{
	if (s == SGX535_2D_RASTER_OK)
		return POULSBACK_TWOD_OK;
	return s == SGX535_2D_RASTER_UNSUPPORTED ? POULSBACK_TWOD_UNSUPPORTED
						 : POULSBACK_TWOD_INVALID;
}

static struct sgx535_2d_raster_rect rect(const struct poulsback_2d_rect *r)
{
	return (struct sgx535_2d_raster_rect){r->x, r->y, r->width, r->height};
}

static int turned(const struct poulsback_2d_op *op)
{
	return !!(op->flags & POULSBACK_2D_TURN_180);
}

/* The source rectangle has the destination's extents. */
static struct sgx535_2d_raster_rect source_rect(const struct poulsback_2d_op *op)
{
	return (struct sgx535_2d_raster_rect){op->src_x, op->src_y, op->rect.width,
					      op->rect.height};
}

/* clip NULL: unclipped. */
static enum poulsback_twod_status encode(const struct sgx535_2d_raster_surface *views,
					 const struct poulsback_2d_op *op,
					 const struct sgx535_2d_raster_rect *clip,
					 poulsback_u32 *words, poulsback_u32 capacity,
					 struct poulsback_twod_plan *p)
{
	const struct sgx535_2d_raster_rect dst = rect(&op->rect), src = source_rect(op);
	const struct sgx535_2d_raster_surface *to = &views[op->dst], *from = &views[op->src];
	const enum sgx535_2d_raster_rop rop = (enum sgx535_2d_raster_rop)op->rop;
	poulsback_u32 *out = words + p->count, space = capacity - p->count;
	enum sgx535_2d_raster_status ret;
	size_t n;
	if (op->kind == POULSBACK_2D_FILL)
		ret = sgx535_2d_raster_fill(to, &dst, clip, op->pixel, rop, out, space, &n);
	else if (op->kind == POULSBACK_2D_OVER)
		ret = sgx535_2d_raster_between(SGX535_2D_RASTER_OVER, from, &src, to, &dst, clip,
					       out, space, &n);
	else if (turned(op))
		ret = sgx535_2d_raster_between(SGX535_2D_RASTER_TURN, from, &src, to, &dst, clip,
					       out, space, &n);
	else
		ret = sgx535_2d_raster_copy(from, &src, to, &dst, clip, rop, out, space, &n);
	if (ret != SGX535_2D_RASTER_OK || !n)
		return status(ret);
	p->count += (poulsback_u32)n;
	p->expected += POULSBACK_TWOD_COUNT_PER_OP;
	return POULSBACK_TWOD_OK;
}

/* Encodes PART, a part of what OP's clipping leaves. A destination that starts off a 64-byte
 * boundary (HW-2D-006) is split into a head up to the boundary and an aligned body. Rows share the
 * start's phase: strides are multiples of 128. Inside one surface, a copy toward larger x runs the
 * body first, so that neither command overwrites what the other still reads. */
static enum poulsback_twod_status encode_part(const struct sgx535_2d_raster_surface *views,
					      const struct poulsback_2d_op *op,
					      const struct sgx535_2d_raster_rect *part,
					      poulsback_u32 *words, poulsback_u32 capacity,
					      struct poulsback_twod_plan *p)
{
	const struct sgx535_2d_raster_surface *d = &views[op->dst];
	const poulsback_u32 bpp = d->format == SGX535_2D_RASTER_RGB565 ? 2 : 4;
	const poulsback_u32 phase =
		(poulsback_u32)(d->offset_bytes + (poulsback_u64)part->x * bpp) & 63U;
	const poulsback_u32 head = phase ? (64 - phase) / bpp : 0;
	struct sgx535_2d_raster_rect parts[2] = {*part, *part};
	enum poulsback_twod_status ret;
	int body_first;
	if (!head || part->width * bpp < POULSBACK_TWOD_SPLIT_BYTES ||
	    part->height < POULSBACK_TWOD_SPLIT_ROWS)
		return encode(views, op, part, words, capacity, p);
	parts[0].width = head;
	parts[1].x += (int32_t)head;
	parts[1].width -= head;
	body_first = op->kind != POULSBACK_2D_FILL && views[op->src].storage_id == d->storage_id &&
		     op->src_x < op->rect.x;
	ret = encode(views, op, &parts[body_first], words, capacity, p);
	if (!ret)
		ret = encode(views, op, &parts[!body_first], words, capacity, p);
	return ret;
}

/* Clips an operation and encodes it, in strips of whole rows when it is over MOST pixels.
 * Inside one surface, a copy toward larger y runs from the bottom, so that no strip overwrites what
 * a later one reads. */
static enum poulsback_twod_status encode_op(const struct sgx535_2d_raster_surface *views,
					    const struct poulsback_2d_op *op, poulsback_u32 *words,
					    poulsback_u32 capacity, struct poulsback_twod_plan *p,
					    poulsback_u32 most, poulsback_u64 *pixels)
{
	const struct sgx535_2d_raster_surface *d = &views[op->dst], *s = &views[op->src];
	const int reads = op->kind != POULSBACK_2D_FILL;
	const struct sgx535_2d_raster_rect dst = rect(&op->rect), src = source_rect(op),
					   clip = rect(&op->clip),
					   *clipped = op->flags & POULSBACK_2D_CLIP ? &clip : NULL;
	struct sgx535_2d_raster_rect drawn, strip;
	enum poulsback_twod_status ret;
	poulsback_u32 size, rows, done;
	int from_bottom;
	if (!sgx535_2d_raster_clipped(reads ? s : NULL, &src, turned(op), d, &dst, clipped, &drawn))
		return encode(views, op, clipped, words, capacity, p); /* its checks */
	/* At most 4095 each way. */
	size = drawn.width * drawn.height;
	rows = size > most ? most / drawn.width : drawn.height;
	from_bottom = reads && s->storage_id == d->storage_id && op->src_y < op->rect.y;
	strip = drawn;
	for (done = 0; done < drawn.height; done += strip.height) {
		strip.height = drawn.height - done < rows ? drawn.height - done : rows;
		strip.y = drawn.y +
			  (int32_t)(from_bottom ? drawn.height - done - strip.height : done);
		ret = encode_part(views, op, &strip, words, capacity, p);
		if (ret)
			return ret;
		*pixels += (poulsback_u64)strip.width * strip.height;
		/* An Over and a turn have a limit of their own: about a millisecond a command. */
		if (*pixels > POULSBACK_2D_MAX_PIXELS ||
		    (size > POULSBACK_2D_MAX_SLOW_PIXELS &&
		     (op->kind == POULSBACK_2D_OVER || turned(op))))
			return POULSBACK_TWOD_INVALID;
	}
	return POULSBACK_TWOD_OK;
}

/* The fields an operation's kind does not use are 0. */
static int op_ok(const struct poulsback_2d_op *op, poulsback_u32 surface_count)
{
	if (op->flags & ~(POULSBACK_2D_CLIP | POULSBACK_2D_TURN_180) ||
	    op->rop > SGX535_2D_RASTER_SET || op->dst >= surface_count)
		return 0;
	if (!(op->flags & POULSBACK_2D_CLIP) &&
	    (op->clip.x || op->clip.y || op->clip.width || op->clip.height))
		return 0;
	switch (op->kind) {
	case POULSBACK_2D_FILL:
		return !turned(op) && !op->src && !op->src_x && !op->src_y;
	case POULSBACK_2D_COPY:
		return !op->pixel && op->src < surface_count &&
		       (!turned(op) || op->rop == SGX535_2D_RASTER_COPY);
	case POULSBACK_2D_OVER:
		return !turned(op) && !op->pixel && !op->rop && op->src < surface_count;
	}
	return 0;
}

/* Encodes a job's operations. TOTAL: the job's words with every operation whole, scratch fill
 * included, or 0 to encode them whole. An operation over a command's pixels becomes strips when it
 * and what follows are more than the port holds: only then can words wait behind it. *large: whether
 * any is over a command's pixels. */
static enum poulsback_twod_status
encode_ops(const struct sgx535_2d_raster_surface *views,
	   const struct poulsback_2d_surface *surfaces, poulsback_u32 surface_count,
	   const struct poulsback_2d_op *ops, poulsback_u32 op_count, poulsback_u32 total,
	   poulsback_u32 *words, poulsback_u32 capacity, struct poulsback_twod_plan *p, int *large)
{
	poulsback_u32 i, start, whole = 0;
	poulsback_u64 pixels = 0, before;
	struct poulsback_twod_plan q;
	enum poulsback_twod_status ret;
	*p = (struct poulsback_twod_plan){0};
	*large = 0;
	for (i = 0; i < op_count; i++) {
		const struct poulsback_2d_op *op = &ops[i];
		if (!op_ok(op, surface_count))
			return POULSBACK_TWOD_INVALID;
		before = pixels;
		q = *p;
		ret = encode_op(views, op, words, capacity, p, POULSBACK_2D_MAX_PIXELS, &pixels);
		if (ret)
			return ret;
		start = whole;
		whole += p->count - q.count;
		if (pixels - before > POULSBACK_TWOD_MAX_COMMAND_PIXELS) {
			*large = 1;
			if (total > start + POULSBACK_TWOD_PORT_WORDS) {
				*p = q;
				pixels = before;
				ret = encode_op(views, op, words, capacity, p,
						POULSBACK_TWOD_MAX_COMMAND_PIXELS, &pixels);
				if (ret)
					return ret;
			}
		}
		p->writes |= 1U << surfaces[op->dst].bo;
	}
	return POULSBACK_TWOD_OK;
}

enum poulsback_twod_status
poulsback_twod_plan(const struct poulsback_bo_span *bos, poulsback_u32 bo_count,
		    const struct poulsback_2d_surface *surfaces, poulsback_u32 surface_count,
		    const struct poulsback_2d_op *ops, poulsback_u32 op_count, poulsback_u32 *words,
		    poulsback_u32 capacity, struct poulsback_twod_plan *plan)
{
	/* Its storage_id matches no BO surface (1-16). */
	static const struct sgx535_2d_raster_surface scratch = {
		.storage_id = ~0ULL,
		.offset_bytes = POULSBACK_VM_2D_SCRATCH_VA - POULSBACK_VM_TWOD_REQ_BASE,
		.allocation_bytes = POULSBACK_VM_PAGE,
		.width = 1,	     /* HW-2D-004 */
		.height = 1,	     /* HW-2D-004 */
		.stride_bytes = 128, /* HW-2D-002 */
		.format = SGX535_2D_RASTER_XRGB8888,
	};
	static const struct sgx535_2d_raster_rect pixel = {0, 0, 1, 1};
	struct sgx535_2d_raster_surface views[POULSBACK_2D_MAX_SURFACES];
	struct poulsback_twod_plan p = {0};
	poulsback_u64 base = POULSBACK_VM_TWOD_REQ_BASE;
	enum poulsback_twod_status ret;
	poulsback_u32 i, total;
	size_t n;
	int large;
	for (i = 0; i < bo_count; i++)
		if (!poulsback_vm_span_ok(POULSBACK_VM_2D, bos[i].va, bos[i].size))
			return POULSBACK_TWOD_INVALID;
	/* Every surface, used or not: an empty fill checks only its destination. */
	for (i = 0; i < surface_count; i++) {
		static const struct sgx535_2d_raster_rect empty = {0, 0, 0, 0};
		ret = surface(bos, bo_count, &surfaces[i], base, &views[i]);
		if (ret)
			return ret;
		ret = status(sgx535_2d_raster_fill(&views[i], &empty, NULL, 0,
						   SGX535_2D_RASTER_COPY, words, 0, &n));
		if (ret)
			return ret;
	}
	ret = encode_ops(views, surfaces, surface_count, ops, op_count, 0, words, capacity, &p,
			 &large);
	total = p.count + SGX535_2D_RASTER_FILL_WORDS;
	if (!ret && large && total > POULSBACK_TWOD_PORT_WORDS)
		ret = encode_ops(views, surfaces, surface_count, ops, op_count, total, words,
				 capacity, &p, &large);
	if (ret)
		return ret;
	if (p.count) {
		ret = status(sgx535_2d_raster_fill(&scratch, &pixel, NULL, 0, SGX535_2D_RASTER_COPY,
						   words + p.count, capacity - p.count, &n));
		if (ret || !n)
			return POULSBACK_TWOD_INVALID;
		p.count += (poulsback_u32)n;
		p.expected += POULSBACK_TWOD_COUNT_PER_OP;
	}
	*plan = p;
	return POULSBACK_TWOD_OK;
}
