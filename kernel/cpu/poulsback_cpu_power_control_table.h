/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* CPU P-state voltage policy for Bonnell Atoms (docs/hardware/cpu-power.md):
 * which BIOS P-state tables cpu_power_control accepts, and the voltage words it writes
 * for a ceiling and per-state requests. Pure; no device access.
 *
 * A P-state word is IA32_PERF_CTL[15:0]: the bus ratio in bits 12:8, the VID
 * in bits 5:0, V = 712.5 mV + 12.5 mV * VID (HW-CPU-002). The chip's fused
 * top and bottom words are IA32_PERF_STATUS[47:32] and [63:48] (HW-CPU-003). */
#ifndef POULSBACK_CPU_POWER_CONTROL_TABLE_H
#define POULSBACK_CPU_POWER_CONTROL_TABLE_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stdint.h>
#endif

#define CPU_POWER_MAX_STATES 16u
#define CPU_POWER_VID_MASK 0x3fu
#define CPU_POWER_RATIO(word) (((word) >> 8) & 0x1fu)
#define CPU_POWER_VID(word) ((word) & CPU_POWER_VID_MASK)
/* Bits a word may carry: the ratio and the VID, nothing else. */
#define CPU_POWER_WORD_BITS 0x1f3fu
#define CPU_POWER_UV_BASE 712500u
#define CPU_POWER_UV_STEP 12500u
#define CPU_POWER_NONE 0xffu /* no request */

/* The BIOS table as cpu_power_control first saw it, top state first. */
struct cpu_power_table {
	uint32_t n;
	uint32_t mhz[CPU_POWER_MAX_STATES];
	uint16_t word[CPU_POWER_MAX_STATES];
};

static inline uint32_t cpu_power_vid_uv(uint32_t vid)
{
	return CPU_POWER_UV_BASE + CPU_POWER_UV_STEP * vid;
}

/* The highest VID whose voltage does not exceed UV; false below VID 0. */
static inline bool cpu_power_uv_vid(uint32_t uv, uint8_t *vid)
{
	uint32_t steps;

	if (uv < CPU_POWER_UV_BASE)
		return false;
	steps = (uv - CPU_POWER_UV_BASE) / CPU_POWER_UV_STEP;
	if (steps > CPU_POWER_VID_MASK)
		steps = CPU_POWER_VID_MASK;
	*vid = (uint8_t)steps;
	return true;
}

/* A table cpu_power_control may lower: 1 to CPU_POWER_MAX_STATES states, each word only
 * ratio and VID, frequency falling with the ratio, the VID never rising as
 * the frequency falls, every frequency within 1 % of ratio * one bus clock
 * (133.33 or 100 MHz), and its first and last words the chip's fused top and
 * bottom words. Anything else keeps the BIOS table untouched. */
static inline bool cpu_power_table_ok(const struct cpu_power_table *t, uint16_t top,
				      uint16_t bottom)
{
	uint32_t i, bus_khz;

	if (t->n < 1 || t->n > CPU_POWER_MAX_STATES || t->word[0] != top ||
	    t->word[t->n - 1] != bottom)
		return false;
	if (!CPU_POWER_RATIO(t->word[0]))
		return false;
	bus_khz = t->mhz[0] * 1000u / CPU_POWER_RATIO(t->word[0]);
	if (!((bus_khz >= 132000 && bus_khz <= 134700) || (bus_khz >= 99000 && bus_khz <= 101000)))
		return false;
	for (i = 0; i < t->n; i++) {
		uint32_t want = CPU_POWER_RATIO(t->word[i]) * bus_khz, got = t->mhz[i] * 1000u;

		if (t->word[i] & ~CPU_POWER_WORD_BITS)
			return false;
		if ((got > want ? got - want : want - got) * 100u > want)
			return false;
		if (i && (CPU_POWER_RATIO(t->word[i]) >= CPU_POWER_RATIO(t->word[i - 1]) ||
			  CPU_POWER_VID(t->word[i]) > CPU_POWER_VID(t->word[i - 1])))
			return false;
	}
	return true;
}

/* The VIDs to write: per state the lowest of the BIOS VID, the ceiling, the
 * state's own request and the VID of the state above (a slower state never
 * runs above a faster one). A request above the BIOS VID or a result below
 * the fused bottom VID is refused (false, OUT unchanged): cpu_power_control never raises
 * a voltage and never goes below the chip's own lowest one. */
static inline bool cpu_power_resolve(const struct cpu_power_table *t, uint8_t ceiling,
				     const uint8_t req[CPU_POWER_MAX_STATES],
				     uint8_t out[CPU_POWER_MAX_STATES])
{
	uint8_t vid[CPU_POWER_MAX_STATES], floor = (uint8_t)CPU_POWER_VID(t->word[t->n - 1]);
	uint32_t i;

	for (i = 0; i < t->n; i++) {
		uint8_t stock = (uint8_t)CPU_POWER_VID(t->word[i]), v = stock;

		if (req[i] != CPU_POWER_NONE) {
			if (req[i] > stock)
				return false;
			v = req[i];
		}
		if (ceiling != CPU_POWER_NONE && ceiling < v)
			v = ceiling;
		if (i && v > vid[i - 1])
			v = vid[i - 1];
		if (v < floor)
			return false;
		vid[i] = v;
	}
	for (i = 0; i < t->n; i++)
		out[i] = vid[i];
	return true;
}

/* The decimal number at *S (1 to MAX digits) into *OUT; *S moves past it. */
static inline bool cpu_power_parse_digits(const char **s, uint32_t max, uint32_t *out)
{
	uint32_t v = 0, digits = 0;

	for (; **s >= '0' && **s <= '9'; (*s)++) {
		if (++digits > max)
			return false;
		v = v * 10u + (uint32_t)(**s - '0');
	}
	*out = v;
	return digits > 0;
}

/* "950" or "937.5" (at most four digits, at most one decimal), then at most a
 * newline and nothing else, to uV; "0" is 0. False for anything else. */
static inline bool cpu_power_parse_mv(const char *s, uint32_t *uv)
{
	uint32_t mv, tenth = 0;

	if (!cpu_power_parse_digits(&s, 4, &mv) || mv > 2000u)
		return false;
	if (*s == '.') {
		s++;
		if (!cpu_power_parse_digits(&s, 1, &tenth))
			return false;
	}
	if (*s == '\n')
		s++;
	if (*s)
		return false;
	*uv = mv * 1000u + tenth * 100u;
	return true;
}

/* "KHZ MV": a frequency in kHz (at most eight digits), one space, then a
 * voltage as cpu_power_parse_mv takes it. False for anything else. */
static inline bool cpu_power_parse_state(const char *s, uint32_t *khz, uint32_t *uv)
{
	uint32_t k;

	if (!cpu_power_parse_digits(&s, 8, &k) || *s != ' ' || !cpu_power_parse_mv(s + 1, uv))
		return false;
	*khz = k;
	return true;
}

/* The word state I gets for VID. */
static inline uint16_t cpu_power_word(const struct cpu_power_table *t, uint32_t i, uint8_t vid)
{
	return (uint16_t)((t->word[i] & ~CPU_POWER_VID_MASK) | vid);
}

#endif
