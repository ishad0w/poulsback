/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */

/* The DDC engine of Oak Trail's HDMI function (8086:080d), polled. HISR's I2C bits latch only while
 * HICR enables them, so the caller must keep the line they raise quiet (HW-GMA600-012). One HI2CHCR
 * write runs a whole E-DDC read through a 64-byte FIFO. The caller owns the bus lock, the HICR lock
 * and the DDC pin mux. Register names: Linux gma500's oaktrail_hdmi_i2c.c (MIT, Intel). */
#ifndef POULSBACK_HDMI_DDC_H
#define POULSBACK_HDMI_DDC_H

#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/types.h>
#else
#include <errno.h>
#include <stdint.h>
#endif

#define POULSBACK_HDMI_HICR 0x1004 /* interrupt enables; bit 0 is HPD's */
#define POULSBACK_HDMI_HISR 0x100c /* write 1 to clear; bit 0 is HPD's */
#define POULSBACK_HDMI_ICRH 0x1100
#define POULSBACK_HDMI_ICRL 0x1104
#define POULSBACK_HDMI_HI2CRDB0 0x1200 /* the read FIFO, 16 dwords */
#define POULSBACK_HDMI_HI2CHCR 0x1240

#define POULSBACK_HDMI_I2C_DONE 0x04u
#define POULSBACK_HDMI_I2C_FULL 0x08u
#define POULSBACK_HDMI_I2C_ERROR 0x10u
#define POULSBACK_HDMI_I2C_BITS                                                                    \
	(POULSBACK_HDMI_I2C_DONE | POULSBACK_HDMI_I2C_FULL | POULSBACK_HDMI_I2C_ERROR)
#define POULSBACK_HDMI_ICRH_RUN 0x0760u
#define POULSBACK_HDMI_ICRH_RESET 0x4000u
#define POULSBACK_HDMI_ICRL_BUSY 0x0cu
#define POULSBACK_HDMI_HCR_EDDC_READ 0x0cu /* segment, offset, read */
#define POULSBACK_HDMI_HCR_NEXT 0x02u	   /* the drained FIFO takes the next 64 */
#define POULSBACK_HDMI_HCR_GO 0x01u
#define POULSBACK_HDMI_DDC_MAX 0xfffu /* HI2CHCR's 12-bit count */

#define POULSBACK_HDMI_DDC_SEGMENT 0x30
#define POULSBACK_HDMI_DDC_EDID 0x50

struct poulsback_hdmi_ddc_io {
	void *ctx;
	uint32_t (*read)(void *ctx, uint32_t reg);
	void (*write)(void *ctx, uint32_t reg, uint32_t value);
	/* A HICR read-modify-write under the lock the hotplug path shares. */
	void (*hicr)(void *ctx, uint32_t clear, uint32_t set);
	void (*sleep_us)(void *ctx, unsigned int us);
};

/* A bus still busy after 15 ms gets one 50 ms soft reset. */
static inline int poulsback_hdmi_ddc_idle(const struct poulsback_hdmi_ddc_io *io)
{
	unsigned int round, i;

	for (round = 0; round < 2; round++) {
		for (i = 0; i < 15; i++) {
			if (!(io->read(io->ctx, POULSBACK_HDMI_ICRL) & POULSBACK_HDMI_ICRL_BUSY))
				return 0;
			io->sleep_us(io->ctx, 1000);
		}
		if (round)
			break;
		io->write(io->ctx, POULSBACK_HDMI_ICRH,
			  POULSBACK_HDMI_ICRH_RUN | POULSBACK_HDMI_ICRH_RESET);
		io->sleep_us(io->ctx, 50000);
		io->write(io->ctx, POULSBACK_HDMI_ICRH, POULSBACK_HDMI_ICRH_RUN);
	}
	return -EBUSY;
}

/* HISR's I2C bits once one of want or ERROR is up, or 0 after 50 ms. */
static inline uint32_t poulsback_hdmi_ddc_wait(const struct poulsback_hdmi_ddc_io *io,
					       uint32_t want)
{
	unsigned int i;

	for (i = 0; i < 100; i++) {
		uint32_t hisr = io->read(io->ctx, POULSBACK_HDMI_HISR) & POULSBACK_HDMI_I2C_BITS;

		if (hisr & (want | POULSBACK_HDMI_I2C_ERROR))
			return hisr;
		io->sleep_us(io->ctx, 500);
	}
	return 0;
}

/* HISR is write-1-to-clear: only the I2C bits are written there and changed in HICR, because bit 0
 * is the hotplug path's. -EIO is a bus error or a short transfer. */
static inline int poulsback_hdmi_ddc_read(const struct poulsback_hdmi_ddc_io *io, uint8_t segment,
					  uint8_t offset, uint8_t *buf, unsigned int len)
{
	unsigned int done = 0;
	int ret;

	if (!len)
		return 0;
	if (len > POULSBACK_HDMI_DDC_MAX)
		return -EINVAL;
	ret = poulsback_hdmi_ddc_idle(io);
	if (ret)
		return ret;
	io->write(io->ctx, POULSBACK_HDMI_HISR, POULSBACK_HDMI_I2C_BITS);
	io->hicr(io->ctx, 0, POULSBACK_HDMI_I2C_BITS);
	io->write(io->ctx, POULSBACK_HDMI_ICRH, POULSBACK_HDMI_ICRH_RUN);
	io->write(io->ctx, POULSBACK_HDMI_HI2CHCR,
		  (uint32_t)len << 20 | (uint32_t)segment << 12 | (uint32_t)offset << 4 |
			  POULSBACK_HDMI_HCR_EDDC_READ | POULSBACK_HDMI_HCR_GO);
	for (;;) {
		uint32_t hisr = poulsback_hdmi_ddc_wait(
			io, done < len ? POULSBACK_HDMI_I2C_FULL | POULSBACK_HDMI_I2C_DONE
				       : POULSBACK_HDMI_I2C_DONE);
		uint32_t fifo[16];
		unsigned int n, i;

		if (!hisr) {
			ret = -ETIMEDOUT;
			break;
		}
		if (hisr & POULSBACK_HDMI_I2C_ERROR) {
			ret = -EIO;
			break;
		}
		if (done < len) {
			n = len - done < 64 ? len - done : 64;
			for (i = 0; i < (n + 3) / 4; i++)
				fifo[i] = io->read(io->ctx, POULSBACK_HDMI_HI2CRDB0 + 4 * i);
			for (i = 0; i < n; i++)
				buf[done + i] = (uint8_t)(fifo[i / 4] >> (8 * (i % 4)));
			done += n;
		}
		if (hisr & POULSBACK_HDMI_I2C_DONE) {
			ret = done == len ? 0 : -EIO;
			break;
		}
		io->write(io->ctx, POULSBACK_HDMI_HISR, POULSBACK_HDMI_I2C_FULL);
		if (done < len)
			io->write(io->ctx, POULSBACK_HDMI_HI2CHCR,
				  io->read(io->ctx, POULSBACK_HDMI_HI2CHCR) |
					  POULSBACK_HDMI_HCR_NEXT);
	}
	io->write(io->ctx, POULSBACK_HDMI_HI2CHCR, 0);
	io->write(io->ctx, POULSBACK_HDMI_HISR, POULSBACK_HDMI_I2C_BITS);
	io->hicr(io->ctx, POULSBACK_HDMI_I2C_BITS, 0);
	return ret;
}

/* What one i2c transfer has written; a STOP resets both (E-DDC). */
struct poulsback_hdmi_ddc_pointers {
	uint8_t segment, offset;
};

/* One message of an i2c transfer: a one-byte write sets the segment or offset, a read of 0x50 runs
 * the E-DDC read and moves the offset on. -ENXIO for another address, -EOPNOTSUPP for another kind
 * of message. */
static inline int poulsback_hdmi_ddc_message(const struct poulsback_hdmi_ddc_io *io,
					     struct poulsback_hdmi_ddc_pointers *p, uint16_t addr,
					     int read, uint8_t *buf, unsigned int len)
{
	int ret;

	if (addr != POULSBACK_HDMI_DDC_SEGMENT && addr != POULSBACK_HDMI_DDC_EDID)
		return -ENXIO;
	if (!read) {
		if (len != 1)
			return -EOPNOTSUPP;
		if (addr == POULSBACK_HDMI_DDC_SEGMENT)
			p->segment = buf[0];
		else
			p->offset = buf[0];
		return 0;
	}
	if (addr != POULSBACK_HDMI_DDC_EDID)
		return -EOPNOTSUPP;
	ret = poulsback_hdmi_ddc_read(io, p->segment, p->offset, buf, len);
	if (!ret)
		p->offset = (uint8_t)(p->offset + len);
	return ret;
}

#endif
