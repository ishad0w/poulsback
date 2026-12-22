// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The Xv 2.2 requests of the overlay path (Xvproto.h) and the two replies it reads, so that the
 * build needs no libxcb-xv. Requests are in the client's byte order; xcb fills in the major opcode
 * and the length. A reply is 32 bytes and 4 times its length word after them. */

#include "../../include/poulsback/poulsback_pbs1.h"
#include "poulsback_va.h"

#include <string.h>

_Static_assert(PB_XV_PUT_IMAGE_BYTES == 40u + POULSBACK_PBS1_SIZE,
               "PutImage is a 40-byte request and the PBS1 payload");

#define XV_INPUT_MASK 0x01u /* XvInputMask */
#define XV_IMAGE_MASK 0x10u /* XvImageMask */
#define XV_REPLY_BYTES 32u
#define XV_ADAPTOR_BYTES 12u       /* sz_xvAdaptorInfo; the name and the formats follow */
#define XV_FORMAT_BYTES 8u         /* sz_xvFormat */
#define XV_IMAGE_FORMAT_BYTES 128u /* sz_xvImageFormatInfo */

static void put16(uint8_t *at, uint32_t v)
{
    const uint16_t w = (uint16_t)v;
    memcpy(at, &w, sizeof(w));
}

static void put32(uint8_t *at, uint32_t v)
{
    memcpy(at, &v, sizeof(v));
}

static uint32_t get16(const uint8_t *at)
{
    uint16_t w;
    memcpy(&w, at, sizeof(w));
    return w;
}

static uint32_t get32(const uint8_t *at)
{
    uint32_t v;
    memcpy(&v, at, sizeof(v));
    return v;
}

static void header(uint8_t *out, uint32_t minor, uint32_t size)
{
    out[0] = 0;
    out[1] = (uint8_t)minor;
    put16(out + 2, size / 4u);
}

size_t pb_xv_request(uint8_t out[PB_XV_REQUEST_BYTES], uint32_t minor, uint32_t first,
                     uint32_t second)
{
    const size_t size =
        minor == PB_XV_QUERY_ADAPTORS || minor == PB_XV_LIST_IMAGE_FORMATS ? 8u : 12u;
    header(out, minor, (uint32_t)size);
    put32(out + 4, first);
    if (size > 8u)
        put32(out + 8, second);
    return size;
}

static void put_rect(uint8_t *at, const struct pb_va_rect *r)
{
    put16(at, (uint32_t)r->x);
    put16(at + 2, (uint32_t)r->y);
    put16(at + 4, r->width);
    put16(at + 6, r->height);
}

void pb_xv_put_image(uint8_t out[PB_XV_PUT_IMAGE_BYTES], uint32_t port, uint32_t drawable,
                     uint32_t gc, const struct poulsback_pbs1 *image, uint32_t width,
                     uint32_t height, const struct pb_va_rect *src, const struct pb_va_rect *dst)
{
    header(out, PB_XV_PUT_IMAGE, PB_XV_PUT_IMAGE_BYTES);
    put32(out + 4, port);
    put32(out + 8, drawable);
    put32(out + 12, gc);
    put32(out + 16, POULSBACK_PBS1_FOURCC);
    put_rect(out + 20, src);
    put_rect(out + 28, dst);
    put16(out + 36, width);
    put16(out + 38, height);
    memcpy(out + 40, image, POULSBACK_PBS1_SIZE);
}

static uint64_t reply_bytes(const uint8_t *reply)
{
    return XV_REPLY_BYTES + 4u * (uint64_t)get32(reply + 4);
}

uint32_t pb_xv_image_ports(const uint8_t *reply, uint32_t *ports, uint32_t max)
{
    const uint64_t size = reply_bytes(reply);
    const uint32_t adaptors = get16(reply + 8);
    uint64_t at = XV_REPLY_BYTES;
    uint32_t n = 0;
    for (uint32_t i = 0; i < adaptors && n < max; i++) {
        if (at + XV_ADAPTOR_BYTES > size)
            break;
        const uint8_t *a = reply + at;
        const uint32_t base_id = get32(a);
        const uint32_t name = get16(a + 4);
        const uint32_t num_ports = get16(a + 6);
        const uint32_t formats = get16(a + 8);
        const uint32_t type = a[10];
        /* The name is padded to 4 bytes. */
        at += XV_ADAPTOR_BYTES + ((name + 3u) & ~3u) + (uint64_t)XV_FORMAT_BYTES * formats;
        if (at > size)
            break;
        if ((type & (XV_INPUT_MASK | XV_IMAGE_MASK)) == (XV_INPUT_MASK | XV_IMAGE_MASK) &&
            num_ports && base_id)
            ports[n++] = base_id;
    }
    return n;
}

bool pb_xv_lists_image(const uint8_t *reply, uint32_t id)
{
    const uint64_t size = reply_bytes(reply);
    const uint32_t formats = get32(reply + 8);
    for (uint64_t i = 0; i < formats && XV_REPLY_BYTES + XV_IMAGE_FORMAT_BYTES * (i + 1u) <= size;
         i++)
        if (get32(reply + XV_REPLY_BYTES + XV_IMAGE_FORMAT_BYTES * i) == id)
            return true;
    return false;
}
