// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The SGX535's words of a described frame (poulsback_frame_desc.h). Every buffer has its GPU
 * address when its words are written, so each word is written once, with its final value. */
#ifndef SGX535_FRAME_EMIT_H
#define SGX535_FRAME_EMIT_H
#include "poulsback_frame.h"
#include "poulsback_frame_desc.h"
#include "sgx_frame_core.h"

/* The PBE words of D's target. */
void sgx535_frame_target(const struct poulsback_frame_desc *d, uint32_t words[4]);
#define SGX535_FRAME_EVENT_WORDS 37u
#define SGX535_FRAME_TASK_BYTES 60u
/* The value that names a background's object: BGOBJTAG's, whose address the kernel adds,
 * and SUBMIT's continuation with the object's BO in its low bits. */
#define SGX535_FRAME_BACKGROUND_TAG UINT32_C(0x02000000)
#endif
