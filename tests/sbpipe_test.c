#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "records.h"

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"

static size_t capacity;
static const char *target = DEV0;
static unsigned char channel_tag;

static void fail(const char *format, ...)
{
	va_list args;

	fprintf(stderr, "FAIL: ");
	va_start(args, format);
	vfprintf(stderr, format, args);
	va_end(args);
	fputc('\n', stderr);
	exit(EXIT_FAILURE);
}

#define CHECK(expr) do { \
	if (!(expr)) \
		fail("line %d: %s (errno=%d)", __LINE__, #expr, errno); \
} while (0)

static int device(const char *path, int mode)
{
	int fd = open(path, mode | O_CLOEXEC);

	if (fd < 0)
		fail("open %s: %s", path, strerror(errno));
	return fd;
}

static double now(void)
{
	struct timespec ts;

	CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void pause_ms(long ms)
{
	struct timespec remaining = { .tv_sec = ms / 1000,
				      .tv_nsec = (ms % 1000) * 1000000 };

	while (nanosleep(&remaining, &remaining) && errno == EINTR)
		;
}

static void fill(int fd)
{
	char *data = malloc(capacity);

	CHECK(data != NULL);
	memset(data, 'f', capacity);
	CHECK(write(fd, data, capacity) == (ssize_t)capacity);
	free(data);
}

static void drain(int fd)
{
	char *data = malloc(capacity);

	CHECK(data != NULL);
	CHECK(read(fd, data, capacity) == (ssize_t)capacity);
	free(data);
}

enum operation { OP_READ, OP_WRITE, OP_POLL_READ, OP_POLL_WRITE };

struct outcome {
	ssize_t n;
	int error;
	short events;
	char byte;
};

struct worker {
	pid_t pid;
	int result_fd;
	int device_fd;
	enum operation op;
};

static void on_signal(int signo)
{
	(void)signo;
}

static struct worker start_worker(int fd, int drop_fd, enum operation op,
				  size_t length)
{
	struct worker worker = { .device_fd = fd, .op = op };
	pid_t parent = getpid();
	int channel[2];

	CHECK(pipe2(channel, O_CLOEXEC) == 0);
	worker.pid = fork();
	CHECK(worker.pid >= 0);
	if (!worker.pid) {
		struct sigaction action = { .sa_handler = on_signal };
		struct outcome result = { 0 };
		char data[RECORD_SIZE];
		struct pollfd pfd = { .fd = fd,
			.events = op == OP_POLL_READ ? POLLIN : POLLOUT };

		CHECK(prctl(PR_SET_PDEATHSIG, SIGKILL) == 0);
		CHECK(getppid() == parent);
		CHECK(sigemptyset(&action.sa_mask) == 0);
		CHECK(sigaction(SIGUSR1, &action, NULL) == 0);
		CHECK(close(channel[0]) == 0);
		if (drop_fd >= 0)
			CHECK(close(drop_fd) == 0);
		memset(data, 'w', sizeof(data));
		errno = 0;
		if (op == OP_READ)
			result.n = read(fd, data, length);
		else if (op == OP_WRITE)
			result.n = write(fd, data, length);
		else
			result.n = poll(&pfd, 1, 5000);
		result.error = errno;
		result.events = pfd.revents;
		result.byte = data[0];
		CHECK(write(channel[1], &result, sizeof(result)) == sizeof(result));
		_exit(0);
	}
	CHECK(close(channel[1]) == 0);
	worker.result_fd = channel[0];
	return worker;
}

static bool waiting(const struct worker *worker)
{
	char path[80];
	long syscall_nr;
	unsigned long first_arg;
	int fields;
	FILE *stream;

	snprintf(path, sizeof(path), "/proc/%ld/syscall", (long)worker->pid);
	stream = fopen(path, "r");
	CHECK(stream != NULL);
	fields = fscanf(stream, "%ld %lx", &syscall_nr, &first_arg);
	CHECK(fclose(stream) == 0);
	if (fields != 2)
		return false;
	if (worker->op == OP_READ)
		return syscall_nr == SYS_read && first_arg == (unsigned long)worker->device_fd;
	if (worker->op == OP_WRITE)
		return syscall_nr == SYS_write && first_arg == (unsigned long)worker->device_fd;
#ifdef SYS_poll
	if (syscall_nr == SYS_poll)
		return true;
#endif
	return syscall_nr == SYS_ppoll;
}

static void await_wait(const struct worker *worker)
{
	struct pollfd pfd = { .fd = worker->result_fd, .events = POLLIN };
	double end = now() + 3.0;

	while (now() < end) {
		CHECK(poll(&pfd, 1, 0) == 0);
		if (waiting(worker)) {
			pause_ms(25);
			CHECK(poll(&pfd, 1, 0) == 0);
			if (waiting(worker))
				return;
		}
		pause_ms(5);
	}
	fail("pid %ld did not block in the expected syscall", (long)worker->pid);
}

static struct outcome finish_worker(struct worker worker)
{
	struct pollfd pfd = { .fd = worker.result_fd, .events = POLLIN };
	struct outcome result;
	int status;

	CHECK(poll(&pfd, 1, 3000) == 1 && (pfd.revents & POLLIN));
	CHECK(read(worker.result_fd, &result, sizeof(result)) == sizeof(result));
	CHECK(close(worker.result_fd) == 0);
	CHECK(waitpid(worker.pid, &status, 0) == worker.pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	return result;
}

static void fifo(void)
{
	char data[16];
	int fd = device(target, O_RDWR | O_NONBLOCK);

	CHECK(write(fd, "abcdef", 6) == 6);
	CHECK(read(fd, data, 2) == 2 && memcmp(data, "ab", 2) == 0);
	CHECK(write(fd, "GH", 2) == 2);
	CHECK(read(fd, data, sizeof(data)) == 6 && memcmp(data, "cdefGH", 6) == 0);
	CHECK(read(fd, data, 1) == -1 && errno == EAGAIN);
	CHECK(read(fd, data, 0) == 0 && write(fd, data, 0) == 0);
	CHECK(close(fd) == 0);
}

static void read_wait(void)
{
	int rd = device(target, O_RDONLY);
	int wr = device(target, O_WRONLY);
	struct worker worker = start_worker(rd, wr, OP_READ, 1);
	struct outcome result;

	await_wait(&worker);
	CHECK(write(wr, "R", 1) == 1);
	result = finish_worker(worker);
	if (result.n != 1 || result.byte != 'R')
		fail("blocked read: n=%zd errno=%d byte=%d", result.n, result.error,
		     result.byte);
	CHECK(close(rd) == 0 && close(wr) == 0);
}

static void end_of_file(void)
{
	char byte;
	int rd = device(target, O_RDONLY);
	int wr;
	struct worker worker;

	CHECK(read(rd, &byte, 1) == 0);
	wr = device(target, O_WRONLY);
	CHECK(write(wr, "d", 1) == 1 && close(wr) == 0);
	CHECK(read(rd, &byte, 1) == 1 && byte == 'd');
	CHECK(read(rd, &byte, 1) == 0);
	wr = device(target, O_WRONLY);
	worker = start_worker(rd, wr, OP_READ, 1);
	await_wait(&worker);
	CHECK(close(wr) == 0);
	CHECK(finish_worker(worker).n == 0);
	CHECK(close(rd) == 0);
}

static void short_write(void)
{
	char *sample = malloc(capacity + 1);
	char *data = malloc(capacity);
	int fd = device(target, O_RDWR | O_NONBLOCK);
	size_t i;

	CHECK(sample && data);
	for (i = 0; i <= capacity; i++)
		sample[i] = (char)(i % 127);
	CHECK(write(fd, sample, capacity - 1) == (ssize_t)(capacity - 1));
	CHECK(read(fd, data, capacity - 3) == (ssize_t)(capacity - 3));
	CHECK(memcmp(data, sample, capacity - 3) == 0);
	CHECK(write(fd, sample, capacity + 1) == (ssize_t)(capacity - 2));
	CHECK(read(fd, data, capacity) == (ssize_t)capacity);
	CHECK(memcmp(data, sample + capacity - 3, 2) == 0);
	CHECK(memcmp(data + 2, sample, capacity - 2) == 0);
	CHECK(close(fd) == 0);
	free(sample);
	free(data);
}

static void write_wait(void)
{
	char byte;
	int fd = device(target, O_RDWR);
	struct worker worker;

	fill(fd);
	worker = start_worker(fd, -1, OP_WRITE, 1);
	await_wait(&worker);
	CHECK(read(fd, &byte, 1) == 1 && byte == 'f');
	CHECK(finish_worker(worker).n == 1);
	drain(fd);
	CHECK(close(fd) == 0);
}

static void atomic_write(void)
{
	char data[RECORD_SIZE];
	int fd = device(target, O_RDWR);
	struct worker worker;
	size_t i;

	fill(fd);
	CHECK(read(fd, data, RECORD_SIZE - 1) == RECORD_SIZE - 1);
	worker = start_worker(fd, -1, OP_WRITE, RECORD_SIZE);
	await_wait(&worker);
	CHECK(read(fd, data, 1) == 1 && data[0] == 'f');
	CHECK(finish_worker(worker).n == RECORD_SIZE);
	for (i = RECORD_SIZE; i < capacity; i++)
		CHECK(read(fd, data, 1) == 1 && data[0] == 'f');
	CHECK(read(fd, data, RECORD_SIZE) == RECORD_SIZE);
	for (i = 0; i < RECORD_SIZE; i++)
		CHECK(data[i] == 'w');
	CHECK(close(fd) == 0);
}

static void nonblock(void)
{
	char data[RECORD_SIZE] = { 0 };
	int fd = device(target, O_RDWR | O_NONBLOCK);

	CHECK(read(fd, data, 1) == -1 && errno == EAGAIN);
	fill(fd);
	CHECK(write(fd, data, 1) == -1 && errno == EAGAIN);
	CHECK(read(fd, data, 1) == 1 && data[0] == 'f');
	CHECK(write(fd, data, RECORD_SIZE) == -1 && errno == EAGAIN);
	CHECK(write(fd, "!", 1) == 1);
	drain(fd);
	CHECK(close(fd) == 0);
}

static void interruption(void)
{
	int fd = device(target, O_RDWR);
	struct worker worker = start_worker(fd, -1, OP_READ, 1);
	struct outcome result;

	await_wait(&worker);
	CHECK(kill(worker.pid, SIGUSR1) == 0);
	result = finish_worker(worker);
	CHECK(result.n == -1 && result.error == EINTR);
	fill(fd);
	worker = start_worker(fd, -1, OP_WRITE, 1);
	await_wait(&worker);
	CHECK(kill(worker.pid, SIGUSR1) == 0);
	result = finish_worker(worker);
	CHECK(result.n == -1 && result.error == EINTR);
	drain(fd);
	CHECK(close(fd) == 0);
	puts("read and write returned EINTR with a handler without SA_RESTART");
}

static void bad_address(void)
{
	long page = sysconf(_SC_PAGESIZE);
	unsigned char data[RECORD_SIZE];
	unsigned char actual[RECORD_SIZE];
	int fd = device(target, O_RDWR | O_NONBLOCK);
	char *mapping, *partial, *padding;

	CHECK(page >= RECORD_SIZE);
	mapping = mmap(NULL, 2 * (size_t)page, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(mapping != MAP_FAILED);
	CHECK(mprotect(mapping + page, (size_t)page, PROT_NONE) == 0);
	partial = mapping + page - RECORD_SIZE / 2;
	padding = calloc(1, capacity);
	CHECK(padding != NULL);
	/* Move both indices to a position where the next record wraps. */
	CHECK(write(fd, padding, capacity - RECORD_SIZE / 2) ==
	      (ssize_t)(capacity - RECORD_SIZE / 2));
	CHECK(read(fd, padding, capacity - RECORD_SIZE / 2) ==
	      (ssize_t)(capacity - RECORD_SIZE / 2));
	memset(partial, 'x', RECORD_SIZE / 2);
	CHECK(syscall(SYS_write, fd, partial, RECORD_SIZE) == -1 && errno == EFAULT);
	CHECK(read(fd, actual, 1) == -1 && errno == EAGAIN);
	make_record(data, 2, 19);
	CHECK(write(fd, data, RECORD_SIZE) == RECORD_SIZE);
	CHECK(syscall(SYS_read, fd, partial, RECORD_SIZE) == -1 && errno == EFAULT);
	CHECK(read(fd, actual, RECORD_SIZE) == RECORD_SIZE);
	CHECK(memcmp(data, actual, RECORD_SIZE) == 0);
	CHECK(read(fd, actual, 1) == -1 && errno == EAGAIN);
	CHECK(munmap(mapping, 2 * (size_t)page) == 0);
	CHECK(close(fd) == 0);
	free(padding);
}

static short readiness(int fd)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN | POLLOUT };

	CHECK(poll(&pfd, 1, 0) >= 0);
	return pfd.revents;
}

static void poll_io(void)
{
	char byte;
	int fd = device(target, O_RDWR | O_NONBLOCK);
	struct worker worker;
	struct outcome result;

	CHECK(readiness(fd) == POLLOUT);
	worker = start_worker(fd, -1, OP_POLL_READ, 0);
	await_wait(&worker);
	CHECK(write(fd, "p", 1) == 1);
	result = finish_worker(worker);
	CHECK(result.n == 1 && result.events == POLLIN);
	CHECK(readiness(fd) == (POLLIN | POLLOUT));
	CHECK(read(fd, &byte, 1) == 1 && byte == 'p');
	fill(fd);
	CHECK(readiness(fd) == POLLIN);
	worker = start_worker(fd, -1, OP_POLL_WRITE, 0);
	await_wait(&worker);
	CHECK(read(fd, &byte, 1) == 1);
	result = finish_worker(worker);
	CHECK(result.n == 1 && result.events == POLLOUT);
	CHECK(write(fd, "p", 1) == 1);
	drain(fd);
	CHECK(close(fd) == 0);
}

static void two_devices(void)
{
	char byte;
	struct stat a, b;
	int fd0 = device(DEV0, O_RDWR | O_NONBLOCK);
	int fd1 = device(DEV1, O_RDWR | O_NONBLOCK);
	int check = device(DEV1, O_RDONLY | O_NONBLOCK);

	CHECK(fstat(fd0, &a) == 0 && fstat(fd1, &b) == 0);
	CHECK(S_ISCHR(a.st_mode) && S_ISCHR(b.st_mode));
	CHECK(major(a.st_rdev) == major(b.st_rdev) && major(a.st_rdev) != 0);
	CHECK(minor(a.st_rdev) == 0 && minor(b.st_rdev) == 1);
	CHECK(lseek(fd0, 0, SEEK_SET) == -1 && errno == ESPIPE);
	CHECK(lseek(fd1, 0, SEEK_SET) == -1 && errno == ESPIPE);
	CHECK(write(fd0, "0", 1) == 1);
	CHECK(read(fd1, &byte, 1) == -1 && errno == EAGAIN);
	CHECK(write(fd1, "1", 1) == 1);
	CHECK(read(fd0, &byte, 1) == 1 && byte == '0');
	CHECK(read(fd1, &byte, 1) == 1 && byte == '1');
	CHECK(close(fd1) == 0);
	CHECK(read(check, &byte, 1) == 0);
	CHECK(close(check) == 0 && close(fd0) == 0);
}

static atomic_uint_least64_t seen[WRITERS][RECORD_LIMIT / 64];
static atomic_uint faults;
static pthread_barrier_t start;
static double deadline;

struct stress_worker {
	uint32_t id;
	int fd;
	uint32_t total;
};

static void start_timing(void)
{
	int result = pthread_barrier_wait(&start);

	CHECK(result == 0 || result == PTHREAD_BARRIER_SERIAL_THREAD);
}

static void *stress_writer(void *arg)
{
	struct stress_worker *worker = arg;
	unsigned char record[RECORD_SIZE];

	start_timing();
	while (now() < deadline) {
		if (worker->total >= RECORD_LIMIT)
			fail("record limit reached for writer %u", worker->id);
		make_record(record, worker->id, worker->total);
		record[RECORD_SIZE - 1] ^= channel_tag;
		if (write(worker->fd, record, RECORD_SIZE) != RECORD_SIZE)
			fail("writer %u did not commit a whole record", worker->id);
		worker->total++;
	}
	CHECK(close(worker->fd) == 0);
	return NULL;
}

static void *stress_reader(void *arg)
{
	struct stress_worker *worker = arg;
	unsigned char record[RECORD_SIZE];
	uint32_t writer, sequence;
	ssize_t n;

	start_timing();
	while ((n = read(worker->fd, record, RECORD_SIZE)) > 0) {
		if (n == RECORD_SIZE)
			record[RECORD_SIZE - 1] ^= channel_tag;
		if (n != RECORD_SIZE || !valid_record(record, &writer, &sequence) ||
		    !mark_record(seen[writer], sequence))
			atomic_fetch_add_explicit(&faults, 1, memory_order_relaxed);
		worker->total++;
	}
	CHECK(n == 0 && close(worker->fd) == 0);
	return NULL;
}

static void stress(unsigned int seconds)
{
	struct stress_worker writers[WRITERS] = { 0 }, readers[READERS] = { 0 };
	pthread_t wthreads[WRITERS], rthreads[READERS];
	uint64_t produced = 0, consumed = 0;
	double started;
	unsigned int i;

	CHECK(pthread_barrier_init(&start, NULL, WRITERS + READERS + 1) == 0);
	for (i = 0; i < WRITERS; i++) {
		writers[i].fd = device(target, O_WRONLY);
		writers[i].id = i;
		CHECK(pthread_create(&wthreads[i], NULL, stress_writer, &writers[i]) == 0);
	}
	for (i = 0; i < READERS; i++) {
		readers[i].fd = device(target, O_RDONLY);
		CHECK(pthread_create(&rthreads[i], NULL, stress_reader, &readers[i]) == 0);
	}
	started = now();
	deadline = started + seconds;
	start_timing();
	for (i = 0; i < WRITERS; i++) {
		CHECK(pthread_join(wthreads[i], NULL) == 0);
		CHECK(writers[i].total > 0);
		produced += writers[i].total;
		printf("writer[%u]=%u\n", i, writers[i].total);
	}
	for (i = 0; i < READERS; i++) {
		CHECK(pthread_join(rthreads[i], NULL) == 0);
		CHECK(readers[i].total > 0);
		consumed += readers[i].total;
		printf("reader[%u]=%u\n", i, readers[i].total);
	}
	printf("elapsed=%.3fs written=%llu read=%llu invalid_or_duplicate=%u\n",
	       now() - started, (unsigned long long)produced,
	       (unsigned long long)consumed, atomic_load(&faults));
	CHECK(now() - started >= seconds);
	CHECK(atomic_load(&faults) == 0 && produced == consumed);
	for (i = 0; i < WRITERS; i++)
		CHECK(complete_records(seen[i], writers[i].total));
	CHECK(pthread_barrier_destroy(&start) == 0);
}

static void checker_fixture(void)
{
	unsigned char record[RECORD_SIZE], second[RECORD_SIZE];
	atomic_uint_least64_t bitmap[] = { ATOMIC_VAR_INIT(0) };
	uint32_t writer, sequence;

	make_record(record, 0, 0);
	CHECK(valid_record(record, &writer, &sequence) && writer == 0 && sequence == 0);
	CHECK(mark_record(bitmap, sequence));
	CHECK(!mark_record(bitmap, sequence));
	CHECK(!complete_records(bitmap, 2));
	make_record(second, 1, 1);
	memcpy(record + RECORD_SIZE / 2, second + RECORD_SIZE / 2, RECORD_SIZE / 2);
	CHECK(!valid_record(record, &writer, &sequence));
	CHECK(mark_record(bitmap, 1));
	CHECK(complete_records(bitmap, 2));
	puts("checker rejected duplicate, missing and interleaved records");
}

/* Compare each operation with a compacting linear queue, never a second ring. */
static void replay(void)
{
	const size_t lengths[] = { 1, 7, 31, 63, 64, 65, 87, 129 };
	unsigned char *q = malloc(capacity), sent[129], got[129];
	size_t used = 0, bytes = 0, rejected = 0, partial = 0, i;
	uint32_t seed = 20261209;
	int fd = device(target, O_RDWR | O_NONBLOCK);

	CHECK(q != NULL);
	for (i = 0; i < 4096; ++i) {
		size_t j, n, expected;
		ssize_t rc;

		seed = 1664525U * seed + 1013904223U;
		n = lengths[(seed >> 20) & 7];
		if (seed >> 31) {
			expected = capacity - used;
			if (expected >= n)
				expected = n;
			else if (n <= RECORD_SIZE)
				expected = 0;
			for (j = 0; j < n; ++j)
				sent[j] = (unsigned char)(seed + j * 17);
			rc = write(fd, sent, n);
			if (expected) {
				CHECK(rc == (ssize_t)expected);
				memcpy(q + used, sent, expected);
				used += expected;
				bytes += expected;
				partial += expected < n;
			}
		} else {
			expected = used < n ? used : n;
			rc = read(fd, got, n);
			if (expected) {
				CHECK(rc == (ssize_t)expected);
				CHECK(!memcmp(q, got, expected));
				used -= expected;
				memmove(q, q + expected, used);
			}
		}
		if (!expected) {
			CHECK(rc == -1 && errno == EAGAIN);
			rejected++;
		}
		CHECK(readiness(fd) == ((used ? POLLIN : 0) |
		       (used < capacity ? POLLOUT : 0)));
	}
	for (i = 0; i < used; ++i)
		CHECK(read(fd, got, 1) == 1 && got[0] == q[i]);
	CHECK(read(fd, got, 1) == -1 && errno == EAGAIN);
	CHECK(bytes > capacity && rejected > 0 && partial > 0);
	printf("model %s cap=%zu steps=4096 bytes=%zu again=%zu short=%zu\n",
	       target, capacity, bytes, rejected, partial);
	CHECK(close(fd) == 0);
	free(q);
}

/* A single byte can satisfy only one of two readers. */
static void one_winner(void)
{
	int rd = device(target, O_RDONLY);
	int wr = device(target, O_WRONLY);
	struct worker jobs[2];
	struct pollfd watch[2];
	int first, other;

	for (int i = 0; i < 2; i++) {
		jobs[i] = start_worker(rd, wr, OP_READ, 1);
		await_wait(&jobs[i]);
		watch[i] = (struct pollfd){ .fd = jobs[i].result_fd, .events = POLLIN };
	}
	CHECK(write(wr, "Q", 1) == 1);
	CHECK(poll(watch, 2, 3000) == 1);
	first = (watch[0].revents & POLLIN) ? 0 : 1;
	other = 1 - first;
	struct outcome answer = finish_worker(jobs[first]);
	CHECK(answer.n == 1 && answer.byte == 'Q');
	await_wait(&jobs[other]);
	CHECK(close(wr) == 0);
	CHECK(finish_worker(jobs[other]).n == 0);
	CHECK(close(rd) == 0);
	printf("race %s: one Q, second reader waited then EOF\n", target);
}

static void writer_alias(void)
{
	int rd = device(target, O_RDONLY | O_NONBLOCK);
	int wr = device(target, O_WRONLY);
	int alias = dup(wr);
	char b;

	CHECK(alias >= 0 && close(wr) == 0);
	CHECK(read(rd, &b, 1) == -1 && errno == EAGAIN);
	CHECK(write(alias, "Z", 1) == 1 && close(alias) == 0);
	CHECK(read(rd, &b, 1) == 1 && b == 'Z');
	CHECK(read(rd, &b, 1) == 0);
	CHECK(close(rd) == 0);
	printf("dup %s: EAGAIN -> Z -> EOF\n", target);
}


int main(int argc, char **argv)
{
	const struct {
		const char *id;
		void (*run)(void);
	} tests[] = {
		{ "T01", fifo }, { "T02", read_wait }, { "T03", end_of_file },
		{ "T04", short_write }, { "T05", write_wait }, { "T06", atomic_write },
		{ "T07", nonblock }, { "T08", interruption }, { "T09", bad_address },
		{ "T10", poll_io }, { "T12", two_devices }, { "T16", checker_fixture },
		{ "T19", replay }, { "T20", one_winner }, { "T21", writer_alias },
	};
	unsigned int i, seconds;
	FILE *param;

	const char *node = getenv("SBPIPE_NODE");

	if (node && !strcmp(node, "1")) {
		target = DEV1;
		channel_tag = 0xa5;
	} else if (node && strcmp(node, "0")) {
		fail("SBPIPE_NODE must be 0 or 1");
	}
	CHECK(argc == 2 || (argc == 3 && !strcmp(argv[1], "T13")));
	if (strcmp(argv[1], "T16")) {
		param = fopen("/sys/module/sbpipe/parameters/capacity", "r");
		CHECK(param != NULL && fscanf(param, "%zu", &capacity) == 1);
		CHECK(fclose(param) == 0 && capacity >= RECORD_SIZE);
	}
	if (!strcmp(argv[1], "T13")) {
		seconds = argc == 3 ? (unsigned int)strtoul(argv[2], NULL, 10) : 60;
		CHECK(seconds >= 60);
		stress(seconds);
	} else {
		for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
			if (!strcmp(argv[1], tests[i].id)) {
				tests[i].run();
				break;
			}
		}
		if (i == sizeof(tests) / sizeof(tests[0]))
			fail("unknown test %s", argv[1]);
	}
	printf("PASS %s\n", argv[1]);
	return EXIT_SUCCESS;
}
