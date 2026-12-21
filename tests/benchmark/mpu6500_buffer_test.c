#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* 单帧24字节，每次最多读取32帧 */
#define FRAME_BYTES  24
#define BATCH_FRAMES 32

/* 保存采样统计信息 */
struct stats {
	unsigned long long count;
	unsigned long long missed;
	unsigned long long peak_after;

	int64_t first;
	int64_t last;

	double mean_ms;
	double m2;
	double min_ms;
	double max_ms;
};

static volatile sig_atomic_t stopped;

/* 信号处理函数只设置退出标志 */
static void stop_capture(int sig)
{
	if (!stopped)
		stopped = sig;
}

/* 清理阶段仍可能收到信号，不让 EINTR 跳过关闭或读回。 */
static int open_attr(int dir, const char *attr, int flags)
{
	int fd;

	do {
		fd = openat(dir, attr, flags);
	} while (fd < 0 && errno == EINTR);
	return fd;
}

/* 读取IIO sysfs属性，去掉末尾换行符 */
static int read_attr(int dir, const char *attr,
		     char *buf, size_t size)
{
	int fd = open_attr(dir, attr, O_RDONLY);
	ssize_t n;

	if (fd < 0) {
		perror(attr);
		return -1;
	}

	do {
		n = read(fd, buf, size - 1);
	} while (n < 0 && errno == EINTR);
	if (n <= 0) {
		if (n == 0)
			errno = EIO;

		perror(attr);
		close(fd);
		return -1;
	}

	close(fd);

	buf[n] = '\0';
	buf[strcspn(buf, "\r\n")] = '\0';

	return 0;
}

/* 写入sysfs属性，用于控制Buffer启停 */
static int write_attr(int dir, const char *attr,
		      const char *value)
{
	int fd = open_attr(dir, attr, O_WRONLY);
	size_t size = strlen(value);
	ssize_t n;

	if (fd < 0) {
		perror(attr);
		return -1;
	}

	do {
		n = write(fd, value, size);
	} while (n < 0 && errno == EINTR);

	if (n != (ssize_t)size) {
		if (n >= 0)
			errno = EIO;

		perror(attr);
		close(fd);
		return -1;
	}

	close(fd);
	return 0;
}

/* 检查sysfs属性是否符合预期 */
static int expect_attr(int dir, const char *attr,
		       const char *expected)
{
	char buf[128];

	if (read_attr(dir, attr, buf, sizeof(buf)) < 0)
		return -1;

	if (strcmp(buf, expected) != 0) {
		fprintf(stderr, "%s: expected %s, got %s\n",
			attr, expected, buf);
		return -1;
	}

	return 0;
}

/* 检查七个扫描通道的数据格式和排列顺序 */
static int check_layout(int dir)
{
	const char *names[] = {
		"in_accel_x",
		"in_accel_y",
		"in_accel_z",
		"in_anglvel_x",
		"in_anglvel_y",
		"in_anglvel_z",
		"in_timestamp"
	};

	char attr[64], index[16];

	for (int i = 0; i < 7; i++) {
		snprintf(attr, sizeof(attr),
			 "scan_elements/%s_en", names[i]);

		if (expect_attr(dir, attr, "1") < 0)
			return -1;

		snprintf(attr, sizeof(attr),
			 "scan_elements/%s_index", names[i]);

		snprintf(index, sizeof(index), "%d", i);

		if (expect_attr(dir, attr, index) < 0)
			return -1;

		snprintf(attr, sizeof(attr),
			 "scan_elements/%s_type", names[i]);

		if (expect_attr(dir, attr,
				i == 6 ? "le:s64/64>>0" :
					 "be:s16/16>>0") < 0)
			return -1;
	}

	return 0;
}

/* 从驱动读取采样频率和转换系数 */
static int read_number(int dir, const char *attr,
		       double *value)
{
	char buf[128], *end;

	if (read_attr(dir, attr, buf, sizeof(buf)) < 0)
		return -1;

	errno = 0;
	*value = strtod(buf, &end);

	if (errno || end == buf || *end ||
	    !isfinite(*value) || *value <= 0) {
		fprintf(stderr, "invalid %s: %s\n", attr, buf);
		return -1;
	}

	return 0;
}

/* 将两个大端字节转换为有符号16位数据 */
static int decode_be16(const unsigned char *p)
{
	int value = ((int)p[0] << 8) | p[1];

	return value >= 0x8000 ?
	       value - 0x10000 : value;
}

/* 与 check_layout 要求的 le:s64/64>>0 一致，允许在其他宿主机回放。 */
static int64_t decode_timestamp(const unsigned char *frame)
{
	uint64_t ts = 0;

	for (int i = 7; i >= 0; i--)
		ts = (ts << 8) | frame[16 + i];
	return ts > INT64_MAX ? -1 : (int64_t)ts;
}

/* 获取单调时钟，用于限制测试时长 */
static int64_t monotonic_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
		return -1;

	return (int64_t)ts.tv_sec * 1000000000LL +
	       ts.tv_nsec;
}

/* 更新采样频率、间隔抖动和漏采统计 */
static int record_sample(struct stats *s, int64_t ts,
			 double period_ms)
{
	double dt, delta;
	long long periods;

	/* 时间戳应当连续递增 */
	if (ts <= 0 || (s->count && ts <= s->last)) {
		fprintf(stderr,
			"invalid or non-monotonic timestamp\n");
		return -1;
	}

	if (!s->count) {
		s->first = ts;
	} else {
		/* 相邻帧时间差，转换为毫秒 */
		dt = (ts - s->last) / 1e6;

		/* Welford算法，在线计算均值与方差 */
		delta = dt - s->mean_ms;
		s->mean_ms += delta / s->count;
		s->m2 += delta * (dt - s->mean_ms);

		if (s->count == 1 || dt < s->min_ms)
			s->min_ms = dt;

		if (s->count == 1 || dt > s->max_ms) {
			s->max_ms = dt;
			s->peak_after = s->count;
		}

		/* 根据采样间隔估算可能漏采的帧数 */
		periods = llround(dt / period_ms);

		if (periods > 1)
			s->missed +=
			    (unsigned long long)(periods - 1);
	}

	s->last = ts;
	s->count++;

	return 0;
}

static int supported_rate(double rate)
{
	return rate == 100 || rate == 125 || rate == 200 || rate == 250;
}

/* 回放和在线采集共用统计，回放不输出宿主机读取文件的速度。 */
static void print_stats(const struct stats *s, double rate)
{
	printf("Target rate       : %.0f Hz\n", rate);
	printf("Received frames   : %llu\n", s->count);
	printf("Timestamp rate    : %.2f Hz\n",
	       (s->count - 1) * 1e9 / (s->last - s->first));
	printf("Mean interval     : %.3f ms\n", s->mean_ms);
	printf("Min / Max interval: %.3f / %.3f ms\n",
	       s->min_ms, s->max_ms);
	printf("Peak after frame  : %llu\n", s->peak_after);
	printf("Interval stddev   : %.3f ms\n",
	       sqrt(fmax(0, s->m2 / (s->count - 1))));
	printf("Estimated missing : %llu\n", s->missed);
}

static int replay(const char *freq)
{
	unsigned char frame[FRAME_BYTES];
	struct stats s = {0};
	char *end;
	double rate = strtod(freq, &end);
	size_t n;

	if (*end || !supported_rate(rate)) {
		fprintf(stderr, "replay rate must be 100, 125, 200 or 250\n");
		return 1;
	}
	while ((n = fread(frame, 1, sizeof(frame), stdin)) == sizeof(frame))
		if (record_sample(&s, decode_timestamp(frame), 1000.0 / rate))
			return 1;
	if (ferror(stdin) || n || s.count < 2) {
		fprintf(stderr, "need at least two complete 24-byte scans\n");
		return 1;
	}
	print_stats(&s, rate);
	return 0;
}

/* 关闭 buffer 后逐个读出本次统计，保留对未提供诊断的旧驱动的兼容。 */
static int report_driver(int dir)
{
	static const char *const names[] = {
		"diag_irqs", "diag_handlers", "diag_read_errors",
		"diag_push_errors", "diag_pushed", "diag_max_irq_gap_ns",
		"diag_max_thread_lag_ns", "diag_max_read_ns"
	};
	char buf[64];

	if (faccessat(dir, names[0], F_OK, 0) && errno == ENOENT) {
		puts("Driver counters unavailable");
		return 0;
	}
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (read_attr(dir, names[i], buf, sizeof(buf)))
			return -1;
		printf("%s=%s\n", names[i], buf);
	}
	return 0;
}

int main(int argc, char **argv)
{
	char sys_path[128], dev_path[64], *end;
	int dir = -1, fd = -1;
	int enabled = 0, ret = 1;
	FILE *save = NULL;
	long seconds;

	double rate, accel_scale, gyro_scale;
	double period_ms;

	int64_t start = 0, now = 0, deadline;

	unsigned char buf[FRAME_BYTES * BATCH_FRAMES];

	struct stats s = {0};
	struct sigaction sa = {
		.sa_handler = stop_capture,
	};

	if (argc == 3 && !strcmp(argv[1], "--replay"))
		return replay(argv[2]);

	/* 第三个参数可选，原样保留完整扫描帧。 */
	if ((argc != 3 && argc != 4) ||
	    strncmp(argv[1], "iio:device", 10) ||
	    strlen(argv[1]) >= 32 ||
	    !argv[1][10] ||
	    strspn(argv[1] + 10, "0123456789") !=
	    strlen(argv[1] + 10)) {
		fprintf(stderr,
			"Usage: %s iio:deviceN seconds [new-file]\n"
			"       %s --replay Hz < scans.bin\n", argv[0], argv[0]);
		return 1;
	}

	errno = 0;
	seconds = strtol(argv[2], &end, 10);

	if (errno || end == argv[2] || *end ||
	    seconds < 1 || seconds > 1800) {
		fprintf(stderr, "seconds must be 1..1800\n");
		return 1;
	}

	snprintf(sys_path, sizeof(sys_path),
		 "/sys/bus/iio/devices/%s", argv[1]);

	snprintf(dev_path, sizeof(dev_path),
		 "/dev/%s", argv[1]);

	dir = open(sys_path, O_RDONLY | O_DIRECTORY);
	if (dir < 0) {
		perror(sys_path);
		goto out;
	}

	/* 检查设备状态及数据帧布局 */
	if (expect_attr(dir, "name", "rk_mpu6500") < 0 ||
	    expect_attr(dir, "buffer/enable", "0") < 0 ||
	    expect_attr(dir, "trigger/current_trigger",
			"rk_mpu6500-1-0068") < 0 ||
	    expect_attr(dir, "current_timestamp_clock",
			"monotonic") < 0 ||
	    check_layout(dir) < 0 ||
	    read_number(dir, "sampling_frequency", &rate) < 0 ||
	    read_number(dir, "in_accel_scale", &accel_scale) < 0 ||
	    read_number(dir, "in_anglvel_scale", &gyro_scale) < 0)
		goto out;

	if (!supported_rate(rate)) {
		fprintf(stderr, "unexpected sampling frequency\n");
		goto out;
	}

	period_ms = 1000.0 / rate;

	/* 非阻塞方式打开IIO字符设备 */
	fd = open(dev_path, O_RDONLY | O_NONBLOCK);
	if (fd < 0) {
		perror(dev_path);
		goto out;
	}

	/* 终端断开或下游退出时也要先关闭本轮 buffer。 */
	sigemptyset(&sa.sa_mask);

	if (sigaction(SIGINT, &sa, NULL) < 0 ||
	    sigaction(SIGTERM, &sa, NULL) < 0 ||
	    sigaction(SIGHUP, &sa, NULL) < 0 ||
	    sigaction(SIGPIPE, &sa, NULL) < 0) {
		perror("sigaction");
		goto out;
	}

	/* 让管道断开在采集期间可见，避免等到进程退出才刷新。 */
	if (setvbuf(stdout, NULL, _IOLBF, 0)) {
		fprintf(stderr, "cannot set line buffering\n");
		goto out;
	}

	if (argc == 4) {
		save = fopen(argv[3], "wbx");
		if (!save) {
			perror(argv[3]);
			goto out;
		}
	}

	/* 由程序开启Buffer，避免提前积累旧数据 */
	if (stopped ||
	    write_attr(dir, "buffer/enable", "1\n") < 0)
		goto out;

	enabled = 1;
	if (expect_attr(dir, "buffer/enable", "1") < 0)
		goto out;

	start = monotonic_ns();
	if (start < 0) {
		perror("clock_gettime");
		goto out;
	}

	deadline = start + seconds * 1000000000LL;

	printf("Target: %.0f Hz, duration: %ld s\n",
	       rate, seconds);

	/* 持续读取IIO Buffer */
	while (!stopped && !ferror(stdout)) {
		struct pollfd pfd = {
			.fd = fd,
			.events = POLLIN,
		};

		ssize_t n;
		int ready;

		now = monotonic_ns();

		if (now < 0) {
			perror("clock_gettime");
			goto out;
		}

		if (now >= deadline)
			break;

		/* 等待数据就绪，最长等待200ms */
		ready = poll(&pfd, 1, 200);

		if (ready < 0) {
			if (errno == EINTR)
				continue;

			perror("poll");
			goto out;
		}

		if (!ready)
			continue;

		if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
			fprintf(stderr, "IIO device poll error\n");
			goto out;
		}

		/* 一次读取多帧二进制数据 */
		n = read(fd, buf, sizeof(buf));

		if (n < 0) {
			if (errno == EAGAIN || errno == EINTR)
				continue;

			perror("read");
			goto out;
		}

		/* 检查数据是否按照完整帧返回 */
		if (!n || n % FRAME_BYTES) {
			fprintf(stderr,
				"incomplete IIO data frame: %zd bytes\n",
				n);
			goto out;
		}

		if (save && fwrite(buf, 1, n, save) != (size_t)n) {
			perror("save scans");
			goto out;
		}

		for (ssize_t off = 0; off < n; off += FRAME_BYTES) {
			const unsigned char *frame = buf + off;
			int64_t ts = decode_timestamp(frame);

			if (record_sample(&s, ts, period_ms) < 0)
				goto out;

			/* 约每秒打印一组数据，减少终端输出开销 */
			if ((s.count - 1) % (unsigned int)rate == 0) {
				printf("n=%llu "
				       "acc=(%.3f, %.3f, %.3f) m/s^2 "
				       "gyro=(%.3f, %.3f, %.3f) rad/s\n",
				       s.count,
				       decode_be16(frame) * accel_scale,
				       decode_be16(frame + 2) * accel_scale,
				       decode_be16(frame + 4) * accel_scale,
				       decode_be16(frame + 6) * gyro_scale,
				       decode_be16(frame + 8) * gyro_scale,
				       decode_be16(frame + 10) * gyro_scale);
			}
		}
	}

	now = monotonic_ns();
	ret = 0;

out:
	/* 打印统计前停止采集，避免慢终端在测量结束后继续积累数据。 */
	if (enabled) {
		int rc = write_attr(dir, "buffer/enable", "0\n");

		if (expect_attr(dir, "buffer/enable", "0") < 0 || rc < 0) {
			fprintf(stderr, "buffer shutdown failed on %s\n", argv[1]);
			ret = 1;
		} else if (report_driver(dir) < 0) {
			ret = 1;
		}
	}

	if (save && fclose(save)) {
		perror("close scans");
		ret = 1;
	}

	if (fd >= 0)
		close(fd);

	if (dir >= 0)
		close(dir);

	if (!ret && (now <= start || s.count < 2)) {
		fprintf(stderr, "not enough valid samples\n");
		ret = 1;
	}
	if (!ret) {
		printf("\n===== Capture result%s =====\n",
		       stopped ? " (interrupted)" : "");
		print_stats(&s, rate);
		printf("Elapsed wall time : %.3f s\n", (now - start) / 1e9);
		printf("Receive rate      : %.2f frames/s\n",
		       s.count * 1e9 / (now - start));
	}
	if (fflush(stdout) || ferror(stdout))
		ret = 1;
	return stopped ? 128 + stopped : ret;
}
