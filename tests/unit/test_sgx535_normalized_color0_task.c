// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_normalized_color0_task.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        assert(x);                                                                                 \
    } while (0)
/* The packed-constant seed's sections (kind, role, resource offset, bytes), each inside the packet
 * and its 4 KiB owner at its alignment, none overlapping another in the packet or in its owner. */
static void seed_layout(const struct sgx535_task_packet *p)
{
    static const uint32_t kind[16] = {
        SGX535_PACKET_VERTICES,     SGX535_PACKET_INDICES,         SGX535_PACKET_VERTEX_USE,
        SGX535_PACKET_FRAGMENT_USE, SGX535_PACKET_STATE_USE,       SGX535_PACKET_EVENT_USE,
        SGX535_PACKET_VERTEX_PDS,   SGX535_PACKET_FRAGMENT_PDS,    SGX535_PACKET_SECONDARY_PDS,
        SGX535_PACKET_STATE_PDS,    SGX535_PACKET_TERMINATE_PDS,   SGX535_PACKET_EVENT_PDS,
        SGX535_PACKET_MTE_STATE,    SGX535_PACKET_TERMINATE_STATE, SGX535_PACKET_PBE_STATE,
        SGX535_PACKET_TA_STREAM};
    static const uint32_t role[16] = {3, 3, 1, 2, 1, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    static const uint32_t offset[16] = {0,   64,  0,   0,   32,  32,  0,   64,
                                        128, 160, 224, 288, 448, 496, 512, 544};
    static const uint32_t bytes[16] = {48, 8, 16, 8, 48, 32, 64, 56, 4, 60, 60, 148, 40, 8, 16, 40};
    CHECK(p->version == SGX535_TASK_PACKET_DRI_VERSION &&
          p->profile == SGX535_TASK_W1_PACKED_CONSTANT && p->section_count == 16 &&
          p->byte_count <= SGX535_TASK_PACKET_BYTES &&
          p->relocation_count <= SGX535_TASK_PACKET_RELOCS);
    for (uint32_t i = 0; i < 16; i++) {
        const struct sgx535_task_packet_section *s = &p->sections[i];
        CHECK(s->kind == kind[i] && s->role == role[i] && s->resource_byte_offset == offset[i] &&
              s->byte_count == bytes[i]);
        CHECK(s->byte_offset + s->byte_count <= p->byte_count &&
              s->resource_byte_offset + s->byte_count <= 4096u && s->alignment &&
              !(s->alignment & (s->alignment - 1u)) &&
              !(s->resource_byte_offset & (s->alignment - 1u)));
        for (uint32_t j = 0; j < i; j++) {
            const struct sgx535_task_packet_section *a = &p->sections[j];
            CHECK(s->byte_offset >= a->byte_offset + a->byte_count ||
                  a->byte_offset >= s->byte_offset + s->byte_count);
            CHECK(s->role != a->role ||
                  s->resource_byte_offset >= a->resource_byte_offset + a->byte_count ||
                  a->resource_byte_offset >= s->resource_byte_offset + s->byte_count);
        }
    }
}
static void pa0_candidate(void)
{
    struct sgx535_normalized_pa0_workspace *w = calloc(1, sizeof(*w));
    struct sgx535_normalized_pa0_task *p = calloc(1, sizeof(*p)), *saved = malloc(sizeof(*saved));
    struct sgx535_normalized_pa0_request r = {.policy = SGX535_NORMALIZED_PA0_RESERVED_SA0_V1,
                                              .core_id = SGX535_ENGINE121_CORE_ID,
                                              .revision = SGX535_ENGINE121_REVISION,
                                              .uniform_word_count = 128};
    CHECK(w && p && saved);
    CHECK(sgx535_normalized_pa0_task_build(&r, p, w) == SGX535_TASK_OK);
    CHECK(!p->fragment.primary_register_count && p->fragment.encoding.temp_register_count == 7 &&
          p->physical_sa_words == 5 && p->logical_uniform_extent == 4 && p->uniform_sa_words == 4 &&
          p->reserved_sa_words == 1 && !p->literal_sa_words && !p->sampler_state_sa_words &&
          p->fragment.secondary_register_count == 5 && p->dms_word == 0x00078000);
    /* Independent register-field reads; no encoder roundtrip supplies these expected indices:
     * two packs, SA2 and SA1, then SA3 and SA4 (source 1 bank and number, source 2's). */
    static const uint32_t reads[2][2] = {{2, 1}, {3, 4}};
    CHECK(p->fragment.encoding.word_count == 4);
    for (unsigned i = 0; i < 2; i++) {
        uint32_t low = p->fragment.encoding.words[2 * i];
        CHECK((low >> 30) == 3 && ((low >> 7) & 127u) == reads[i][0]);
        CHECK(((low >> 28) & 3u) == 3 && (low & 127u) == reads[i][1]);
    }
    for (unsigned i = 0; i < 4; i++) {
        CHECK(p->logical_uniform_words_used[i / 32] & (1u << (i % 32)));
        CHECK(p->fragment.uniform_words_used[(i + 1) / 32] & (1u << ((i + 1) % 32)));
    }
    /* The raw 64x64 packed-constant seed the no-input mask template starts from. */
    CHECK(w->common.seed.width == 64 && w->common.seed.height == 64 &&
          w->common.seed.section_count == 16);
    seed_layout(&w->common.seed);
    *saved = *p;
    /* A refusal leaves the output untouched. */
    r.constant_flags = 0x80;
    CHECK(sgx535_normalized_pa0_task_build(&r, p, w) == SGX535_TASK_UNSUPPORTED &&
          !memcmp(p, saved, sizeof(*p)));
    r.constant_flags = 0;
    /* Four uniform words are enough; three are not. */
    r.uniform_word_count = 4;
    CHECK(sgx535_normalized_pa0_task_build(&r, p, w) == SGX535_TASK_OK &&
          p->physical_sa_words == 5);
    r.uniform_word_count = 3;
    CHECK(sgx535_normalized_pa0_task_build(&r, p, w) == SGX535_TASK_UNSUPPORTED);
    r.uniform_word_count = 128;
    CHECK(sgx535_normalized_pa0_task_build(&r, p, NULL) == SGX535_TASK_INVALID);
    free(saved);
    free(p);
    free(w);
    puts(
        "PASS PA0 ordinary SA candidate: logical/physical registers, DMS word, raw seed and atomic "
        "refusal; CPU only");
}

int main(void)
{
    pa0_candidate();
    printf("PASS normalized PA0 task: %u checks\n", checks);
    return 0;
}
