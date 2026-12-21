/* SPDX-License-Identifier: GPL-2.0 */
#ifndef RK_SPI_LOOP_H
#define RK_SPI_LOOP_H

#define RK_LOOP_MAX 4096U

/* 覆盖短帧、常见 FIFO 边界两侧和 spidev 的默认整页缓冲。 */
static const unsigned int rk_loop_lengths[] = {
	1, 2, 3, 15, 16, 17, 31, 32, 33, 63, 64, 65, 255, 256, 257, 1024,
	RK_LOOP_MAX
};

/* 每帧改变序列。RX 预置反码，未写回的字节也能被发现。 */
static inline void rk_loop_fill(unsigned char *tx, unsigned char *rx,
				unsigned int len, unsigned int seq)
{
	unsigned int i, x = 0x9e3779b9U ^ seq;

	for (i = 0; i < len; i++) {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		tx[i] = x;
		rx[i] = ~tx[i];
	}
}

#endif
