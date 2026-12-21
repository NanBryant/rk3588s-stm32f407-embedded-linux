// SPDX-License-Identifier: GPL-2.0
/* Orange Pi 5 Pro 外部回环。无参数、错参数和 --selftest 都不会打开设备。 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/spi/spidev.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#include "spi_loop.h"

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define DEVICE "/dev/spidev0.0"
#define SYS "/sys/bus/spi/devices/spi0.0"
#define DT "/sys/firmware/devicetree/base"
#define ROUNDS 16

static volatile sig_atomic_t interrupted;

static void request_stop(int signo)
{
	interrupted = signo;
}

/* 通过设备号和设备树核对打开的节点。拒绝别名、其他总线以及非 M2 配置。 */
static int same_file(const char *a, const char *b)
{
	struct stat x, y;

	return !stat(a, &x) && !stat(b, &y) &&
		x.st_dev == y.st_dev && x.st_ino == y.st_ino;
}

static int matches(const char *path, const void *value, size_t size)
{
	unsigned char data[128];
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return 0;
	n = read(fd, data, sizeof(data));
	close(fd);
	return size < sizeof(data) && n == (ssize_t)size && !memcmp(data, value, size);
}

static int target_ok(int fd)
{
	static const char model[] = "RK3588S OPi 5 Pro";
	static const char compat[] = "rockchip,spidev";
	struct stat st;
	char number[48];
	unsigned char pins[8];
	int a, b;

	if (fstat(fd, &st) || !S_ISCHR(st.st_mode))
		return 0;
	snprintf(number, sizeof(number), "%u:%u\n", major(st.st_rdev), minor(st.st_rdev));
	a = open(DT "/pinctrl/spi0/spi0m2-cs0/phandle", O_RDONLY);
	b = open(DT "/pinctrl/spi0/spi0m2-pins/phandle", O_RDONLY);
	int m2 = a >= 0 && b >= 0 && read(a, pins, 4) == 4 && read(b, pins + 4, 4) == 4;
	if (a >= 0)
		close(a);
	if (b >= 0)
		close(b);
	return m2 && matches(DT "/spi@feb00000/pinctrl-0", pins, sizeof(pins)) &&
		matches(DT "/model", model, sizeof(model)) &&
		same_file(SYS "/of_node", DT "/spi@feb00000/spidev@0") &&
		matches(SYS "/of_node/compatible", compat, sizeof(compat)) &&
		same_file(SYS "/driver", "/sys/bus/spi/drivers/spidev") &&
		matches(SYS "/spidev/spidev0.0/dev", number, strlen(number));
}

static uint64_t now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static int verify(int n, const uint8_t *tx, const uint8_t *rx,
		  unsigned int len, unsigned int *bad)
{
	if (n < 0)
		return n;
	if ((unsigned int)n != len)
		return -EMSGSIZE;
	for (unsigned int i = 0; i < len; i++) {
		if (rx[i] != tx[i]) {
			*bad = i;
			return -EBADMSG;
		}
	}
	return 0;
}

static int selftest(void)
{
	uint8_t tx[RK_LOOP_MAX], rx[RK_LOOP_MAX];
	unsigned int bytes = 0, bad = 0;

	for (unsigned int i = 0; i < COUNT(rk_loop_lengths); i++) {
		unsigned int n = rk_loop_lengths[i];

		if (!n || n > sizeof(tx))
			return 1;
		rk_loop_fill(tx, rx, n, i);
		if (verify(n, tx, rx, n, &bad) != -EBADMSG || bad != 0)
			return 1;
		memcpy(rx, tx, n);
		if (verify(n, tx, rx, n, &bad) ||
		    verify(n - 1, tx, rx, n, &bad) != -EMSGSIZE ||
		    verify(-ETIMEDOUT, tx, rx, n, &bad) != -ETIMEDOUT)
			return 1;
		rx[n - 1] ^= 1;
		if (verify(n, tx, rx, n, &bad) != -EBADMSG || bad != n - 1)
			return 1;
		bytes += n;
	}
	if (bytes != 6230 || COUNT(rk_loop_lengths) != 17)
		return 1;
	puts("PASS  SPI selftest: 17 lengths, echo, missing RX, short, timeout, last-byte error");
	return 0;
}

static int series(int fd, uint32_t mode, unsigned int hz, unsigned int *seq)
{
	uint8_t tx[RK_LOOP_MAX], rx[RK_LOOP_MAX];
	unsigned int bytes = 0, start_seq = *seq;
	uint64_t start = now_ns(), worst = 0;

	for (unsigned int j = 0; j < ROUNDS; j++) {
		for (unsigned int i = 0; i < COUNT(rk_loop_lengths); i++) {
			unsigned int len = rk_loop_lengths[i], bad = 0;
			struct spi_ioc_transfer xfer = {
				.tx_buf = (uintptr_t)tx, .rx_buf = (uintptr_t)rx,
				.len = len, .speed_hz = hz, .bits_per_word = 8,
			};
			if (interrupted)
				return 1;
			rk_loop_fill(tx, rx, len, *seq);
			uint64_t t0 = now_ns();
			int n = ioctl(fd, SPI_IOC_MESSAGE(1), &xfer);
			int result = n < 0 ? -errno : n;
			uint64_t elapsed = now_ns() - t0;
			int rc = verify(result, tx, rx, len, &bad);

			if (rc) {
				fprintf(stderr, "FAIL mode=%u requested_hz=%u seq=%u len=%u result=%d %s",
					mode, hz, *seq, len, result, strerror(-rc));
				if (rc == -EBADMSG)
					fprintf(stderr, " index=%u tx=%02x rx=%02x", bad, tx[bad], rx[bad]);
				fputc('\n', stderr);
				return 1;
			}
			if (elapsed > worst)
				worst = elapsed;
			(*seq)++;
			bytes += len;
		}
	}
	printf("mode=%u requested_hz=%u frames=%u bytes=%u elapsed_us=%" PRIu64
	       " max_ioctl_us=%" PRIu64 "\n", mode, hz, *seq - start_seq,
	       bytes, (now_ns() - start) / 1000, worst / 1000);
	return 0;
}

static int set_mode(int fd, uint32_t mode)
{
	uint32_t check;

	if (ioctl(fd, SPI_IOC_WR_MODE32, &mode) || ioctl(fd, SPI_IOC_RD_MODE32, &check)) {
		perror("SPI mode");
		return 1;
	}
	if (check != mode) {
		fprintf(stderr, "mode readback %u, expected %u\n", check, mode);
		return 1;
	}
	return 0;
}

static int run(int fd)
{
	struct sigaction action = { .sa_handler = request_stop };
	static const unsigned int hz[] = { 500000, 1000000, 4000000, 8000000 };
	static const uint32_t modes[] = { SPI_MODE_0, SPI_MODE_3 };
	unsigned int seq = 0;
	uint32_t original, limit;
	uint8_t bits;
	int rc = 1;

	if (flock(fd, LOCK_EX | LOCK_NB) || !target_ok(fd)) {
		fputs("Require idle Orange Pi 5 Pro SPI0_M2 CS0 spidev\n", stderr);
		return 1;
	}
	if (ioctl(fd, SPI_IOC_RD_MODE32, &original) ||
	    ioctl(fd, SPI_IOC_RD_BITS_PER_WORD, &bits) ||
	    ioctl(fd, SPI_IOC_RD_MAX_SPEED_HZ, &limit)) {
		perror("SPI configuration");
		return 1;
	}
	printf("spi0.0 original_mode=%u bpw=%u limit_hz=%u\n", original, bits, limit);
	if (original != SPI_MODE_0 || bits != 8 || limit < hz[COUNT(hz) - 1])
		return 1;
	sigemptyset(&action.sa_mask);
	if (sigaction(SIGINT, &action, NULL) || sigaction(SIGTERM, &action, NULL) ||
	    sigaction(SIGHUP, &action, NULL))
		return 1;
	/* 仅改模式，速率和位宽逐帧传入，普通错误也走恢复路径。 */
	for (unsigned int m = 0; m < COUNT(modes); m++) {
		if (set_mode(fd, modes[m]))
			goto restore;
		for (unsigned int k = 0; k < COUNT(hz); k++)
			if (series(fd, modes[m], hz[k], &seq))
				goto restore;
	}
	rc = 0;
restore:
	if (set_mode(fd, original) || interrupted)
		return 1;
	if (!rc)
		printf("PASS  spidev external loop: frames=%u restored_mode=%u\n", seq, original);
	return rc;
}

int main(int argc, char **argv)
{
	int fd, rc;

	if (argc == 2 && !strcmp(argv[1], "--selftest"))
		return selftest();
	if (argc == 2 && !strcmp(argv[1], "--probe")) {
		fd = open(DEVICE, O_PATH | O_CLOEXEC | O_NOFOLLOW);
		if (fd < 0)
			return 1;
		rc = !target_ok(fd);
		close(fd);
		return rc;
	}
	if (argc != 2 || strcmp(argv[1], "--opi5pro-19-21")) {
		fprintf(stderr, "Usage: %s --selftest | --probe | --opi5pro-19-21\n", argv[0]);
		return 2;
	}
	fd = open(DEVICE, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0) {
		perror(DEVICE);
		return 1;
	}
	rc = run(fd);
	close(fd);
	return rc;
}
