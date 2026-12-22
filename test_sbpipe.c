#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"
#define DEFAULT_CAP 4096

// Ban ghi 32 byte cho test ghi nguyen tu <= 64B va stress test
#define REC_MAGIC 0x53425050u // "SBPP"
#define REC_SIZE  32

struct __attribute__((packed)) record {
	uint32_t magic;
	uint32_t writer_id;
	uint32_t seq;
	uint32_t len;
	uint8_t  payload[12];
	uint32_t checksum;
};

static uint32_t calc_checksum(const struct record *r)
{
	uint32_t sum = r->magic ^ (r->writer_id * 2654435761u) ^
		       (r->seq * 2246822519u) ^ r->len;
	for (int i = 0; i < 12; i++)
		sum = (sum * 33u) ^ r->payload[i];
	return sum;
}

static void fill_record(struct record *r, uint32_t writer_id, uint32_t seq)
{
	r->magic = REC_MAGIC;
	r->writer_id = writer_id;
	r->seq = seq;
	r->len = REC_SIZE;
	for (int i = 0; i < 12; i++)
		r->payload[i] = (uint8_t)((writer_id * 31u + seq * 17u + i) & 0xff);
	r->checksum = calc_checksum(r);
}

static int verify_record(const struct record *r, int num_writers)
{
	if (r->magic != REC_MAGIC)
		return 0;
	if (r->len != REC_SIZE)
		return 0;
	if (r->writer_id >= (uint32_t)num_writers)
		return 0;
	if (r->checksum != calc_checksum(r))
		return 0;
	return 1;
}

static int g_pass = 0;
static int g_fail = 0;

static void report(const char *tc, const char *name, int ok, const char *detail)
{
	if (ok) {
		g_pass++;
		printf("[PASS] %s: %s", tc, name);
	} else {
		g_fail++;
		printf("[FAIL] %s: %s", tc, name);
	}
	if (detail && detail[0] != '\0')
		printf(" (%s)", detail);
	printf("\n");
	fflush(stdout);
}

static volatile sig_atomic_t g_got_sig = 0;
static void sig_handler(int sig)
{
	(void)sig;
	g_got_sig = 1;
}

static double now_sec(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static ssize_t read_full(int fd, void *buf, size_t n)
{
	size_t done = 0;
	uint8_t *p = buf;
	while (done < n) {
		ssize_t r = read(fd, p + done, n - done);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (r == 0)
			return (ssize_t)done;
		done += (size_t)r;
	}
	return (ssize_t)done;
}

static ssize_t write_full(int fd, const void *buf, size_t n)
{
	size_t done = 0;
	const uint8_t *p = buf;
	while (done < n) {
		ssize_t w = write(fd, p + done, n - done);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		done += (size_t)w;
	}
	return (ssize_t)done;
}

static void drain_device(const char *path)
{
	int fd = open(path, O_RDONLY | O_NONBLOCK);
	if (fd < 0)
		return;
	char tmp[512];
	while (read(fd, tmp, sizeof(tmp)) > 0)
		;
	close(fd);
}

// TC01: 2 thiet bi doc lap
static void test_tc01_independent_devices(void)
{
	drain_device(DEV0);
	drain_device(DEV1);

	int r0 = open(DEV0, O_RDONLY | O_NONBLOCK);
	int w0 = open(DEV0, O_WRONLY | O_NONBLOCK);
	int r1 = open(DEV1, O_RDONLY | O_NONBLOCK);
	int w1 = open(DEV1, O_WRONLY | O_NONBLOCK);
	if (r0 < 0 || w0 < 0 || r1 < 0 || w1 < 0) {
		report("TC01", "Two independent devices", 0, strerror(errno));
		if (r0 >= 0) close(r0);
		if (w0 >= 0) close(w0);
		if (r1 >= 0) close(r1);
		if (w1 >= 0) close(w1);
		return;
	}

	const char *m0 = "DEV0_DATA";
	const char *m1 = "DEV1_OTHER";
	char b0[32] = {0}, b1[32] = {0};

	int ok = 1;
	if (write(w0, m0, strlen(m0)) != (ssize_t)strlen(m0)) ok = 0;
	if (write(w1, m1, strlen(m1)) != (ssize_t)strlen(m1)) ok = 0;
	if (read(r0, b0, sizeof(b0)) != (ssize_t)strlen(m0) || strcmp(b0, m0) != 0) ok = 0;
	if (read(r1, b1, sizeof(b1)) != (ssize_t)strlen(m1) || strcmp(b1, m1) != 0) ok = 0;

	// Kiem tra doc DEV0 khong ra du lieu cua DEV1
	if (write(w1, m1, strlen(m1)) != (ssize_t)strlen(m1)) ok = 0;
	errno = 0;
	if (read(r0, b0, sizeof(b0)) != -1 || errno != EAGAIN) ok = 0;
	if (read(r1, b1, sizeof(b1)) != (ssize_t)strlen(m1)) ok = 0;

	close(r0); close(w0); close(r1); close(w1);
	report("TC01", "Two independent devices (/dev/sbpipe0, /dev/sbpipe1)", ok, "");
}

// TC02: stream_open() -> lseek() tra ve -ESPIPE
static void test_tc02_lseek_espipe(void)
{
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		report("TC02", "lseek() returns ESPIPE", 0, strerror(errno));
		return;
	}
	int ok = 1;
	errno = 0;
	if (lseek(fd, 0, SEEK_SET) != -1 || errno != ESPIPE) ok = 0;
	errno = 0;
	if (lseek(fd, 1, SEEK_CUR) != -1 || errno != ESPIPE) ok = 0;
	errno = 0;
	if (lseek(fd, 0, SEEK_END) != -1 || errno != ESPIPE) ok = 0;
	close(fd);
	report("TC02", "stream_open() makes lseek() return -ESPIPE", ok, "");
}

// TC03: Doc/ghi FIFO co ban va xoa khoi buffer
static void test_tc03_fifo_basic(void)
{
	drain_device(DEV0);
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		report("TC03", "FIFO read/write ordering", 0, strerror(errno));
		return;
	}
	const char *msg = "0123456789ABCDEF";
	char out[32] = {0};
	int ok = 1;

	if (write(fd, msg, 16) != 16) ok = 0;
	if (read(fd, out, 6) != 6 || memcmp(out, "012345", 6) != 0) ok = 0;
	if (read(fd, out + 6, 10) != 10 || memcmp(out, msg, 16) != 0) ok = 0;
	errno = 0;
	if (read(fd, out, 1) != -1 || errno != EAGAIN) ok = 0;

	close(fd);
	report("TC03", "Basic FIFO read/write & consumption", ok, "");
}

// TC04: read() ngu khi rong va tinh day khi co writer ghi
struct delayed_arg {
	int fd;
	int delay_ms;
	const char *msg;
	size_t len;
};

static void *delayed_writer(void *arg)
{
	struct delayed_arg *a = arg;
	usleep((useconds_t)a->delay_ms * 1000u);
	ssize_t n = write(a->fd, a->msg, a->len);
	(void)n;
	return NULL;
}

static void test_tc04_read_blocks_until_data(void)
{
	drain_device(DEV0);
	int rfd = open(DEV0, O_RDONLY);
	int wfd = open(DEV0, O_WRONLY);
	if (rfd < 0 || wfd < 0) {
		report("TC04", "read() blocks until data arrives", 0, strerror(errno));
		if (rfd >= 0) close(rfd);
		if (wfd >= 0) close(wfd);
		return;
	}

	const char *msg = "WAKEUP_READER";
	struct delayed_arg arg = { .fd = wfd, .delay_ms = 200, .msg = msg, .len = strlen(msg) };
	pthread_t th;
	pthread_create(&th, NULL, delayed_writer, &arg);

	double t0 = now_sec();
	char buf[32] = {0};
	ssize_t n = read(rfd, buf, sizeof(buf));
	double dt = now_sec() - t0;

	pthread_join(th, NULL);
	close(rfd);
	close(wfd);

	int ok = (n == (ssize_t)strlen(msg) && strcmp(buf, msg) == 0 && dt >= 0.15);
	char detail[64];
	snprintf(detail, sizeof(detail), "elapsed=%.3fs, n=%zd", dt, n);
	report("TC04", "read() sleeps when empty and wakes on write", ok, detail);
}

// TC05: read() tra 0 (EOF) khi rong va khong con writer
static void *delayed_close_writer(void *arg)
{
	int fd = *(int *)arg;
	usleep(150 * 1000);
	close(fd);
	return NULL;
}

static void test_tc05_read_eof_no_writer(void)
{
	drain_device(DEV0);
	int rfd = open(DEV0, O_RDONLY);
	if (rfd < 0) {
		report("TC05", "read() returns 0 (EOF) with no writer", 0, strerror(errno));
		return;
	}

	char buf[16];
	ssize_t n1 = read(rfd, buf, sizeof(buf)); // EOF ngay lap tuc

	// Kiem tra reader dang ngu tinh day tra 0 khi writer cuoi dong
	int wfd = open(DEV0, O_WRONLY);
	pthread_t th;
	pthread_create(&th, NULL, delayed_close_writer, &wfd);
	double t0 = now_sec();
	ssize_t n2 = read(rfd, buf, sizeof(buf));
	double dt = now_sec() - t0;
	pthread_join(th, NULL);
	close(rfd);

	int ok = (n1 == 0 && n2 == 0 && dt >= 0.10);
	char detail[64];
	snprintf(detail, sizeof(detail), "n1=%zd, n2=%zd, dt=%.3fs", n1, n2, dt);
	report("TC05", "read() returns 0 (EOF) when empty and no writers", ok, detail);
}

// TC06: write() luu toi da so byte con cho trong
static void test_tc06_write_partial_space(int cap)
{
	drain_device(DEV0);
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		report("TC06", "write() partial free space", 0, strerror(errno));
		return;
	}
	char *buf = malloc((size_t)cap);
	if (!buf) {
		close(fd);
		report("TC06", "write() partial free space", 0, "malloc failed");
		return;
	}
	memset(buf, 'A', (size_t)cap);

	int leave = 100;
	if (leave >= cap) leave = cap / 2;
	ssize_t w1 = write(fd, buf, (size_t)(cap - leave));
	ssize_t w2 = write(fd, buf, (size_t)(leave + 200));

	int ok = (w1 == cap - leave && w2 == leave);
	char detail[64];
	snprintf(detail, sizeof(detail), "cap=%d, w1=%zd, w2=%zd (exp %d)", cap, w1, w2, leave);

	free(buf);
	close(fd);
	drain_device(DEV0);
	report("TC06", "write() stores max available bytes on partial space", ok, detail);
}

// TC07: write() ngu khi buffer day cho den khi reader doc bot
static void *delayed_reader(void *arg)
{
	int fd = *(int *)arg;
	usleep(200 * 1000);
	char tmp[256];
	ssize_t n = read(fd, tmp, sizeof(tmp));
	(void)n;
	return NULL;
}

static void test_tc07_write_blocks_when_full(int cap)
{
	drain_device(DEV0);
	int rfd = open(DEV0, O_RDONLY);
	int wfd = open(DEV0, O_WRONLY);
	if (rfd < 0 || wfd < 0) {
		report("TC07", "write() blocks when full", 0, strerror(errno));
		if (rfd >= 0) close(rfd);
		if (wfd >= 0) close(wfd);
		return;
	}

	char *fill = malloc((size_t)cap);
	memset(fill, 'F', (size_t)cap);
	(void)write_full(wfd, fill, (size_t)cap);

	pthread_t th;
	pthread_create(&th, NULL, delayed_reader, &rfd);

	double t0 = now_sec();
	ssize_t w = write(wfd, "EXTRA_DATA", 10);
	double dt = now_sec() - t0;

	pthread_join(th, NULL);
	free(fill);
	close(rfd);
	close(wfd);
	drain_device(DEV0);

	int ok = (w == 10 && dt >= 0.15);
	char detail[64];
	snprintf(detail, sizeof(detail), "elapsed=%.3fs, w=%zd", dt, w);
	report("TC07", "write() sleeps when full and wakes when reader frees space", ok, detail);
}

// TC08: write() <= 64 byte nguyen tu voi nhieu luong ghi
struct atomic_arg {
	int writer_id;
	int count;
	int fd;
};

static void *atomic_writer_fn(void *arg)
{
	struct atomic_arg *a = arg;
	int fd = a->fd;
	if (fd < 0)
		return (void *)1;
	uint8_t msg[64];
	memset(msg, (uint8_t)('A' + a->writer_id), sizeof(msg));
	for (int i = 0; i < a->count; i++) {
		ssize_t w = write(fd, msg, sizeof(msg));
		if (w != 64) {
			// ghi thieu voi goi <= 64 byte la loi
			close(fd);
			return (void *)1;
		}
	}
	close(fd);
	return NULL;
}

static void test_tc08_atomic_write_64(int cap)
{
	drain_device(DEV0);
	const int nwriters = 4;
	const int per_writer = 200;
	const int total_msgs = nwriters * per_writer;

	int rfd = open(DEV0, O_RDONLY);
	if (rfd < 0) {
		report("TC08", "Atomic write() <= 64 bytes", 0, strerror(errno));
		return;
	}

	pthread_t th[4];
	struct atomic_arg args[4];
	// Mo san fd ghi truoc khi tao luong de reader khong gap EOF som
	for (int i = 0; i < nwriters; i++) {
		args[i].writer_id = i;
		args[i].count = per_writer;
		args[i].fd = open(DEV0, O_WRONLY);
		if (args[i].fd < 0) {
			for (int j = 0; j < i; j++)
				close(args[j].fd);
			close(rfd);
			report("TC08", "Atomic write() <= 64 bytes", 0, strerror(errno));
			return;
		}
	}
	for (int i = 0; i < nwriters; i++) {
		pthread_create(&th[i], NULL, atomic_writer_fn, &args[i]);
	}

	int ok = 1;
	int msgs_read = 0;
	int bad_interleave = 0;
	uint8_t buf[64];

	while (msgs_read < total_msgs) {
		ssize_t n = read_full(rfd, buf, 64);
		if (n != 64) {
			ok = 0;
			break;
		}
		uint8_t tag = buf[0];
		if (tag < 'A' || tag >= 'A' + nwriters) {
			bad_interleave++;
			ok = 0;
		}
		for (int j = 1; j < 64; j++) {
			if (buf[j] != tag) {
				bad_interleave++;
				ok = 0;
				break;
			}
		}
		msgs_read++;
	}

	for (int i = 0; i < nwriters; i++) {
		void *ret = NULL;
		pthread_join(th[i], &ret);
		if (ret != NULL)
			ok = 0;
	}
	close(rfd);

	// Kiem tra ghi 64B khi con < 64B trong voi O_NONBLOCK phai tra -EAGAIN
	drain_device(DEV0);
	if (cap >= 64) {
		int nfd = open(DEV0, O_RDWR | O_NONBLOCK);
		if (nfd >= 0) {
			char *pad = malloc((size_t)cap);
			if (pad) {
				memset(pad, 'Z', (size_t)cap);
				if (write_full(nfd, pad, (size_t)(cap - 30)) != cap - 30)
					ok = 0;
				errno = 0;
				if (write(nfd, pad, 64) != -1 || errno != EAGAIN)
					ok = 0;
				free(pad);
			}
			close(nfd);
		} else {
			ok = 0;
		}
		drain_device(DEV0);
	}

	char detail[96];
	snprintf(detail, sizeof(detail), "msgs=%d/%d, bad=%d", msgs_read, total_msgs, bad_interleave);
	report("TC08", "Atomic write() <= 64B never interleaves", ok, detail);
}

// TC09: O_NONBLOCK tra ve -EAGAIN
static void test_tc09_nonblock_eagain(int cap)
{
	drain_device(DEV0);
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		report("TC09", "O_NONBLOCK returns EAGAIN", 0, strerror(errno));
		return;
	}

	int ok = 1;
	char tmp[32];
	errno = 0;
	if (read(fd, tmp, sizeof(tmp)) != -1 || errno != EAGAIN) ok = 0;

	char *fill = malloc((size_t)cap);
	memset(fill, 'X', (size_t)cap);
	if (write_full(fd, fill, (size_t)cap) != cap) ok = 0;

	errno = 0;
	if (write(fd, "Z", 1) != -1 || errno != EAGAIN) ok = 0;

	free(fill);
	close(fd);
	drain_device(DEV0);
	report("TC09", "O_NONBLOCK returns -EAGAIN on empty read & full write", ok, "");
}

// TC10: Nhan tin hieu khi dang ngu -> EINTR (-ERESTARTSYS)
static void test_tc10_signal_interrupt(int cap)
{
	drain_device(DEV0);
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sig_handler;
	sa.sa_flags = 0; // khong dat SA_RESTART
	sigaction(SIGALRM, &sa, NULL);

	int ok = 1;
	int rfd = open(DEV0, O_RDONLY);
	int wfd = open(DEV0, O_WRONLY);
	if (rfd < 0 || wfd < 0) {
		report("TC10", "Signal interrupts read()/write()", 0, strerror(errno));
		if (rfd >= 0) close(rfd);
		if (wfd >= 0) close(wfd);
		return;
	}

	// read() dang ngu
	g_got_sig = 0;
	struct itimerval it = { {0, 0}, {0, 150000} };
	setitimer(ITIMER_REAL, &it, NULL);
	char buf[16];
	errno = 0;
	ssize_t r = read(rfd, buf, sizeof(buf));
	int r_err = errno;
	int r_ok = (r == -1 && r_err == EINTR && g_got_sig);

	// Dien day buffer roi cho write() ngu
	char *fill = malloc((size_t)cap);
	memset(fill, 'S', (size_t)cap);
	(void)write_full(wfd, fill, (size_t)cap);
	free(fill);

	g_got_sig = 0;
	it.it_value.tv_usec = 150000;
	setitimer(ITIMER_REAL, &it, NULL);
	errno = 0;
	ssize_t w = write(wfd, "Q", 1);
	int w_err = errno;
	int w_ok = (w == -1 && w_err == EINTR && g_got_sig);

	close(rfd);
	close(wfd);
	drain_device(DEV0);

	ok = (r_ok && w_ok);
	char detail[96];
	snprintf(detail, sizeof(detail), "read=(%zd,%s) write=(%zd,%s)",
		 r, strerror(r_err), w, strerror(w_err));
	report("TC10", "Signal interrupts sleeping read()/write() (-ERESTARTSYS/EINTR)", ok, detail);
}

// TC11: Con tro user loi -> -EFAULT, buffer khong doi
static void test_tc11_efault_buffer_unchanged(void)
{
	drain_device(DEV0);
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		report("TC11", "Invalid user pointer returns EFAULT", 0, strerror(errno));
		return;
	}

	const char *seed = "PRESERVED_DATA_1234";
	size_t slen = strlen(seed);
	if (write(fd, seed, slen) != (ssize_t)slen) {
		close(fd);
		report("TC11", "Invalid user pointer returns EFAULT", 0, "seed write failed");
		return;
	}

	void *bad = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (bad == MAP_FAILED)
		bad = (void *)0xdeadbeefULL;

	int ok = 1;
	errno = 0;
	ssize_t w = write(fd, bad, 16);
	int w_err = errno;
	if (w != -1 || w_err != EFAULT) ok = 0;

	// Kiem tra them nhanh > 64B (kvmalloc) cung tra -EFAULT va giu nguyen buffer
	errno = 0;
	ssize_t w2 = write(fd, bad, 128);
	int w2_err = errno;
	if (w2 != -1 || w2_err != EFAULT) ok = 0;

	errno = 0;
	ssize_t r = read(fd, bad, slen);
	int r_err = errno;
	if (r != -1 || r_err != EFAULT) ok = 0;

	// Kiem tra du lieu goc trong buffer van con nguyen
	char check[64] = {0};
	ssize_t n = read(fd, check, sizeof(check));
	if (n != (ssize_t)slen || strcmp(check, seed) != 0) ok = 0;

	if (bad != (void *)0xdeadbeefULL)
		munmap(bad, 4096);
	close(fd);

	char detail[128];
	snprintf(detail, sizeof(detail), "w16=(%zd,%d) w128=(%zd,%d) r=(%zd,%d) preserved=%s",
		 w, w_err, w2, w2_err, r, r_err, (n == (ssize_t)slen && strcmp(check, seed) == 0) ? "yes" : "no");
	report("TC11", "Invalid user ptr returns -EFAULT and leaves buffer unchanged", ok, detail);
}

// TC12: poll() bao san sang doc / ghi
static void test_tc12_poll(int cap)
{
	drain_device(DEV0);
	int rfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	int wfd = open(DEV0, O_WRONLY | O_NONBLOCK);
	if (rfd < 0 || wfd < 0) {
		report("TC12", "poll() behavior", 0, strerror(errno));
		if (rfd >= 0) close(rfd);
		if (wfd >= 0) close(wfd);
		return;
	}

	int ok = 1;
	struct pollfd p[2];

	// Rong: ghi duoc, chua doc duoc
	p[0].fd = rfd; p[0].events = POLLIN; p[0].revents = 0;
	p[1].fd = wfd; p[1].events = POLLOUT; p[1].revents = 0;
	poll(p, 2, 50);
	if (p[0].revents & POLLIN) ok = 0;
	if (!(p[1].revents & POLLOUT)) ok = 0;

	// Co du lieu: vua doc duoc vua ghi duoc
	if (write(wfd, "HELLO", 5) != 5) ok = 0;
	p[0].revents = 0; p[1].revents = 0;
	poll(p, 2, 50);
	if (!(p[0].revents & POLLIN)) ok = 0;
	if (!(p[1].revents & POLLOUT)) ok = 0;

	// Day: doc duoc, khong ghi duoc
	char *fill = malloc((size_t)cap);
	memset(fill, 'P', (size_t)cap);
	if (write(wfd, fill, (size_t)(cap - 5)) != cap - 5) ok = 0;
	p[0].revents = 0; p[1].revents = 0;
	poll(p, 2, 50);
	if (!(p[0].revents & POLLIN)) ok = 0;
	if (p[1].revents & POLLOUT) ok = 0;

	free(fill);
	close(rfd);
	close(wfd);
	drain_device(DEV0);
	report("TC12", "poll() reports POLLIN when data and POLLOUT when space", ok, "");
}

// TC14: Stress test da luong (4 luong ghi + 4 luong doc, >= 60s)
#define STRESS_WRITERS 4
#define STRESS_READERS 4

struct stress_ctx {
	int duration_sec;
	int wfd;
	int rfd;
	volatile int stop_error;

	pthread_mutex_t stat_lock;
	uint64_t written_count[STRESS_WRITERS];
	uint64_t read_count[STRESS_WRITERS];
	uint64_t corrupt_count;
	uint64_t dup_count;
};

// Bitmap dong theo tung writer de kiem tra trung lap
struct writer_seen {
	uint8_t *bits;
	size_t   cap_bytes;
};

static struct writer_seen g_seen[STRESS_WRITERS];
static uint64_t g_max_seq[STRESS_WRITERS];

static int seen_mark_and_check(uint32_t wid, uint32_t seq)
{
	size_t byte = seq / 8;
	uint8_t mask = (uint8_t)(1u << (seq % 8));
	if (byte >= g_seen[wid].cap_bytes) {
		size_t new_cap = g_seen[wid].cap_bytes ? g_seen[wid].cap_bytes * 2 : 8192;
		while (new_cap <= byte)
			new_cap *= 2;
		uint8_t *nb = realloc(g_seen[wid].bits, new_cap);
		if (!nb)
			return -1;
		memset(nb + g_seen[wid].cap_bytes, 0, new_cap - g_seen[wid].cap_bytes);
		g_seen[wid].bits = nb;
		g_seen[wid].cap_bytes = new_cap;
	}
	if (g_seen[wid].bits[byte] & mask)
		return 1; // doc trung
	g_seen[wid].bits[byte] |= mask;
	if ((uint64_t)seq + 1 > g_max_seq[wid])
		g_max_seq[wid] = (uint64_t)seq + 1;
	return 0;
}

struct stress_worker_arg {
	struct stress_ctx *ctx;
	uint32_t id;
};

static void *stress_writer_fn(void *arg)
{
	struct stress_worker_arg *wa = arg;
	struct stress_ctx *ctx = wa->ctx;
	uint32_t wid = wa->id;
	double deadline = now_sec() + ctx->duration_sec;
	uint32_t seq = 0;
	struct record rec;

	while (now_sec() < deadline && !ctx->stop_error) {
		fill_record(&rec, wid, seq);
		ssize_t w = write(ctx->wfd, &rec, sizeof(rec));
		if (w < 0) {
			if (errno == EINTR && !ctx->stop_error)
				continue;
			ctx->stop_error = 1;
			break;
		}
		if (w != (ssize_t)sizeof(rec)) {
			// ghi <= 64B khong duoc ghi thieu
			pthread_mutex_lock(&ctx->stat_lock);
			ctx->corrupt_count++;
			pthread_mutex_unlock(&ctx->stat_lock);
			ctx->stop_error = 1;
			break;
		}
		seq++;
	}

	pthread_mutex_lock(&ctx->stat_lock);
	ctx->written_count[wid] = seq;
	pthread_mutex_unlock(&ctx->stat_lock);
	return NULL;
}

static void *stress_reader_fn(void *arg)
{
	struct stress_worker_arg *wa = arg;
	struct stress_ctx *ctx = wa->ctx;
	struct record rec;

	for (;;) {
		if (ctx->stop_error) {
			// Tiep tuc doc xa den khi writer dong fd de khong lam treo luong ghi
			ssize_t d = read(ctx->rfd, &rec, sizeof(rec));
			if (d <= 0)
				break;
			continue;
		}
		ssize_t n = read_full(ctx->rfd, &rec, sizeof(rec));
		if (n == 0)
			break; // EOF
		if (n < 0) {
			ctx->stop_error = 1;
			break;
		}
		if (n != (ssize_t)sizeof(rec) || !verify_record(&rec, STRESS_WRITERS)) {
			pthread_mutex_lock(&ctx->stat_lock);
			ctx->corrupt_count++;
			int too_many = (ctx->corrupt_count >= 10);
			pthread_mutex_unlock(&ctx->stat_lock);
			if (too_many)
				ctx->stop_error = 1;
			continue;
		}

		pthread_mutex_lock(&ctx->stat_lock);
		int dup = seen_mark_and_check(rec.writer_id, rec.seq);
		if (dup == 1)
			ctx->dup_count++;
		else if (dup == 0)
			ctx->read_count[rec.writer_id]++;
		else
			ctx->stop_error = 1;
		pthread_mutex_unlock(&ctx->stat_lock);
	}
	return NULL;
}

static void test_tc14_stress(int duration_sec)
{
	drain_device(DEV0);
	memset(g_seen, 0, sizeof(g_seen));
	memset(g_max_seq, 0, sizeof(g_max_seq));

	struct stress_ctx ctx;
	memset(&ctx, 0, sizeof(ctx));
	ctx.duration_sec = duration_sec;
	pthread_mutex_init(&ctx.stat_lock, NULL);

	ctx.rfd = open(DEV0, O_RDONLY);
	ctx.wfd = open(DEV0, O_WRONLY);
	if (ctx.rfd < 0 || ctx.wfd < 0) {
		report("TC14", "Multi-threaded stress test", 0, strerror(errno));
		if (ctx.rfd >= 0) close(ctx.rfd);
		if (ctx.wfd >= 0) close(ctx.wfd);
		return;
	}

	// Cai SIGALRM de danh thuc luong bi ket neu chay tren driver bo khoa
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sig_handler;
	sa.sa_flags = 0;
	sigaction(SIGALRM, &sa, NULL);

	printf("[INFO] TC14: running 4 writers + 4 readers for %d seconds...\n", duration_sec);
	fflush(stdout);

	pthread_t wth[STRESS_WRITERS], rth[STRESS_READERS];
	struct stress_worker_arg warg[STRESS_WRITERS], rarg[STRESS_READERS];

	for (int i = 0; i < STRESS_READERS; i++) {
		rarg[i].ctx = &ctx;
		rarg[i].id = (uint32_t)i;
		pthread_create(&rth[i], NULL, stress_reader_fn, &rarg[i]);
	}
	for (int i = 0; i < STRESS_WRITERS; i++) {
		warg[i].ctx = &ctx;
		warg[i].id = (uint32_t)i;
		pthread_create(&wth[i], NULL, stress_writer_fn, &warg[i]);
	}

	double join_deadline = now_sec() + duration_sec + 3.0;
	for (int i = 0; i < STRESS_WRITERS; i++) {
		for (;;) {
			struct timespec ts;
			clock_gettime(CLOCK_REALTIME, &ts);
			ts.tv_sec += 1;
			if (pthread_timedjoin_np(wth[i], NULL, &ts) == 0)
				break;
			if (ctx.stop_error || now_sec() >= join_deadline) {
				ctx.stop_error = 1;
				pthread_kill(wth[i], SIGALRM);
			}
		}
	}

	// Dong fd ghi de cac reader doc not du lieu roi nhan EOF
	close(ctx.wfd);
	ctx.wfd = -1;

	for (int i = 0; i < STRESS_READERS; i++) {
		for (;;) {
			struct timespec ts;
			clock_gettime(CLOCK_REALTIME, &ts);
			ts.tv_sec += 2;
			if (pthread_timedjoin_np(rth[i], NULL, &ts) == 0)
				break;
			ctx.stop_error = 1;
			pthread_kill(rth[i], SIGALRM);
		}
	}

	close(ctx.rfd);
	pthread_mutex_destroy(&ctx.stat_lock);

	uint64_t total_written = 0, total_read = 0, missing = 0;
	for (int w = 0; w < STRESS_WRITERS; w++) {
		total_written += ctx.written_count[w];
		total_read += ctx.read_count[w];
		if (ctx.written_count[w] > ctx.read_count[w])
			missing += ctx.written_count[w] - ctx.read_count[w];
		free(g_seen[w].bits);
		g_seen[w].bits = NULL;
	}

	int ok = (!ctx.stop_error &&
		  ctx.corrupt_count == 0 &&
		  ctx.dup_count == 0 &&
		  missing == 0 &&
		  total_written > 0 &&
		  total_written == total_read);

	char detail[160];
	snprintf(detail, sizeof(detail),
		 "written=%llu read=%llu missing=%llu dup=%llu corrupt=%llu stop_err=%d",
		 (unsigned long long)total_written,
		 (unsigned long long)total_read,
		 (unsigned long long)missing,
		 (unsigned long long)ctx.dup_count,
		 (unsigned long long)ctx.corrupt_count,
		 ctx.stop_error);
	report("TC14", "Stress test (4W+4R, every byte read exactly once)", ok, detail);
}

int main(int argc, char **argv)
{
	int stress_sec = 60;
	int cap = DEFAULT_CAP;
	int stress_only = 0;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--stress-sec") == 0 && i + 1 < argc) {
			stress_sec = atoi(argv[++i]);
		} else if (strcmp(argv[i], "--capacity") == 0 && i + 1 < argc) {
			cap = atoi(argv[++i]);
		} else if (strcmp(argv[i], "--stress-only") == 0) {
			stress_only = 1;
		}
	}

	printf("=== sbpipe test suite (stress=%ds, capacity=%d) ===\n", stress_sec, cap);
	if (!stress_only) {
		test_tc01_independent_devices();
		test_tc02_lseek_espipe();
		test_tc03_fifo_basic();
		test_tc04_read_blocks_until_data();
		test_tc05_read_eof_no_writer();
		test_tc06_write_partial_space(cap);
		test_tc07_write_blocks_when_full(cap);
		test_tc08_atomic_write_64(cap);
		test_tc09_nonblock_eagain(cap);
		test_tc10_signal_interrupt(cap);
		test_tc11_efault_buffer_unchanged();
		test_tc12_poll(cap);
	}
	test_tc14_stress(stress_sec);

	printf("=== SUMMARY: PASS=%d FAIL=%d ===\n", g_pass, g_fail);
	return (g_fail == 0) ? 0 : 1;
}
