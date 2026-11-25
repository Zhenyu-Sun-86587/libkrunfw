// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <linux/smolvm_guest_gate_poc.h>

static int sleep_ms(unsigned int ms)
{
	struct timespec delay = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };

	while (nanosleep(&delay, &delay) < 0)
		if (errno != EINTR)
			return -1;
	return 0;
}

int main(void)
{
	struct sgp_request request;
	struct sgp_report report;
	struct stat info;
	const uint64_t *counters;
	int counter_file, gate;
	size_t index;
	volatile char stack_pages[16 * 1024];

	gate = open(SGP_DEVICE, O_RDWR | O_CLOEXEC);
	if (gate < 0)
		return 1;
	counter_file = open(SGP_COUNTERS, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (counter_file < 0 || fstat(counter_file, &info) < 0 ||
	    !S_ISREG(info.st_mode) || info.st_uid != 0 ||
	    info.st_size != (off_t)(SGP_COUNTER_COUNT * sizeof(*counters)))
		return 1;
	counters = mmap(NULL, info.st_size, PROT_READ, MAP_SHARED | MAP_POPULATE,
			counter_file, 0);
	close(counter_file);
	if (counters == MAP_FAILED || mlockall(MCL_CURRENT | MCL_FUTURE) < 0)
		return 1;
	for (index = 0; index < sizeof(stack_pages); index += 4096)
		stack_pages[index] = 0;
	if (sleep_ms(1) < 0)
		return 1;

	/* After READY there are no filesystem lookups or child processes. */
	if (ioctl(gate, SGP_READY, &request) < 0)
		return 1;
	switch (request.action) {
	case SGP_KILL_HELPER:
		kill(getpid(), SIGKILL);
		return 1;
	case SGP_TIMEOUT:
		return sleep_ms(request.hold_ms * 2) < 0;
	case SGP_RELEASE:
	case SGP_ABORT:
		for (index = 0; index < SGP_COUNTER_COUNT; index++)
			report.before[index] = __atomic_load_n(&counters[index], __ATOMIC_RELAXED);
		if (sleep_ms(150) < 0)
			return 1;
		for (index = 0; index < SGP_COUNTER_COUNT; index++)
			report.after[index] = __atomic_load_n(&counters[index], __ATOMIC_RELAXED);
		return ioctl(gate, SGP_REPORT, &report) < 0;
	default:
		return 1;
	}
}
