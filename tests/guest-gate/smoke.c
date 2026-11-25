// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <linux/smolvm_guest_gate_poc.h>

#include "fuse.h"

enum blocker_kind {
	NO_BLOCKER,
	D_STATE_BLOCKER,
	FUSE_BLOCKER,
};

static pid_t children[SGP_COUNTER_COUNT];
static pid_t blocker;
static int own_counter_file;
static uint64_t *counters;
static int gate;

static void stop_child(pid_t child)
{
	if (child > 0) {
		kill(child, SIGKILL);
		waitpid(child, NULL, 0);
	}
}

static void cleanup(void)
{
	cleanup_fuse_request();
	for (int index = 0; index < SGP_COUNTER_COUNT; index++)
		stop_child(children[index]);
	stop_child(blocker);
	if (own_counter_file)
		unlink(SGP_COUNTERS);
}

static void fail(const char *message)
{
	perror(message);
	exit(1);
}

struct counter_task {
	int cpu;
	uint64_t *counter;
};

static int count(void *arg)
{
	struct counter_task *task = arg;
	cpu_set_t cpus;

	CPU_ZERO(&cpus);
	CPU_SET(task->cpu, &cpus);
	if (sched_setaffinity(0, sizeof(cpus), &cpus) < 0)
		return 1;
	for (;;)
		__atomic_fetch_add(task->counter, 1, __ATOMIC_RELAXED);
}

static void start_counters(void)
{
	static char stack[64 * 1024] __attribute__((aligned(16)));
	cpu_set_t cpus;
	int selected[2], found = 0;

	if (sched_getaffinity(0, sizeof(cpus), &cpus) < 0)
		fail("sched_getaffinity");
	for (int cpu = 0; cpu < CPU_SETSIZE && found < 2; cpu++)
		if (CPU_ISSET(cpu, &cpus))
			selected[found++] = cpu;
	if (found < 2) {
		fprintf(stderr, "two Guest vCPUs are required\n");
		exit(1);
	}
	for (int index = 0; index < SGP_COUNTER_COUNT; index++) {
		struct counter_task task = { .cpu = selected[index % 2], .counter = &counters[index] };
		if (index == SGP_COUNTER_COUNT - 1) {
			children[index] = clone(count, stack + sizeof(stack),
						CLONE_NEWPID | SIGCHLD, &task);
		} else {
			children[index] = fork();
			if (children[index] == 0)
				_exit(count(&task));
		}
		if (children[index] < 0)
			fail("create pinned counter (last counter requires a new PID namespace)");
	}
}

static void sample(uint64_t values[SGP_COUNTER_COUNT])
{
	for (int index = 0; index < SGP_COUNTER_COUNT; index++)
		values[index] = __atomic_load_n(&counters[index], __ATOMIC_RELAXED);
}

static void wait_for_progress(const uint64_t before[SGP_COUNTER_COUNT])
{
	for (int attempt = 0; attempt < 200; attempt++) {
		uint64_t now[SGP_COUNTER_COUNT];
		int index;

		sample(now);
		for (index = 0; index < SGP_COUNTER_COUNT; index++)
			if (now[index] <= before[index])
				break;
		if (index == SGP_COUNTER_COUNT)
			return;
		usleep(10000);
	}
	fprintf(stderr, "a pinned counter failed to advance after thaw\n");
	exit(1);
}

static uint64_t now_ns(void)
{
	struct timespec now;

	if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
		fail("clock_gettime");
	return (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

static void start_blocker(void)
{
	char path[64];

	blocker = fork();
	if (blocker < 0)
		fail("fork D-state test");
	if (blocker == 0)
		_exit(ioctl(gate, SGP_BLOCK, 2600) < 0);
	snprintf(path, sizeof(path), "/proc/%d/stat", blocker);
	for (int attempt = 0; attempt < 100; attempt++) {
		FILE *status = fopen(path, "r");
		char line[512], *command_end;

		if (status) {
			if (fgets(line, sizeof(line), status) &&
			    (command_end = strrchr(line, ')')) && command_end[2] == 'D') {
				fclose(status);
				return;
			}
			fclose(status);
		}
		usleep(1000);
	}
	fprintf(stderr, "D-state test task did not enter uninterruptible sleep\n");
	exit(1);
}

static void run_gate(const char *label, unsigned int action, unsigned int outcome,
		     int expected_error, enum blocker_kind blocker_kind)
{
	struct sgp_request request = {
		.action = action,
		.freeze_ms = blocker_kind == NO_BLOCKER ? 1000 : 150,
		.hold_ms = 800,
	};
	struct sgp_result result;
	uint64_t after[SGP_COUNTER_COUNT];
	uint64_t start = now_ns();

	if (blocker_kind == D_STATE_BLOCKER)
		start_blocker();
	if (blocker_kind == FUSE_BLOCKER && start_fuse_request() < 0)
		fail("start pending FUSE lookup");
	if (ioctl(gate, SGP_RUN, &request) < 0)
		fail("SGP_RUN");
	while (ioctl(gate, SGP_STATUS, &result) < 0) {
		if (errno != EAGAIN)
			fail("SGP_STATUS");
		if (now_ns() - start > UINT64_C(10000000000)) {
			fprintf(stderr, "%s did not complete within ten seconds\n", label);
			exit(1);
		}
		usleep(10000);
	}
	if (result.outcome != outcome || result.error != expected_error ||
	    (blocker_kind == NO_BLOCKER ? result.held_ns == 0 : result.held_ns != 0)) {
		fprintf(stderr, "%s outcome=%u want=%u error=%d held_ns=%" PRIu64 "\n",
			label, result.outcome, outcome, result.error, (uint64_t)result.held_ns);
		exit(1);
	}
	if (outcome == SGP_RELEASED || outcome == SGP_ABORTED) {
		for (int index = 0; index < SGP_COUNTER_COUNT; index++) {
			if (result.counters.before[index] == 0 ||
			    result.counters.before[index] != result.counters.after[index]) {
				fprintf(stderr, "%s counter %d moved or was not running\n", label, index);
				exit(1);
			}
		}
		if (result.held_ns < UINT64_C(150000000)) {
			fprintf(stderr, "%s held shorter than the helper sampling window\n", label);
			exit(1);
		}
	}
	sample(after);
	wait_for_progress(after);
	if (blocker_kind == D_STATE_BLOCKER) {
		int status;
		if (waitpid(blocker, &status, 0) != blocker || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
			fail("D-state test task return");
		blocker = 0;
	}
	if (blocker_kind == FUSE_BLOCKER && finish_fuse_request() < 0)
		fail("finish pending FUSE lookup");
	printf("%s outcome=%u freeze_ns=%" PRIu64 " held_ns=%" PRIu64 " post_thaw_counters=advanced\n",
	       label, result.outcome, (uint64_t)result.freeze_ns, (uint64_t)result.held_ns);
}

int main(void)
{
	const size_t length = SGP_COUNTER_COUNT * sizeof(*counters);
	uint64_t initial[SGP_COUNTER_COUNT] = { 0 };
	struct sgp_request request;
	struct stat counter_info;
	int counter_file;

	atexit(cleanup);
	signal(SIGPIPE, SIG_IGN);
	gate = open(SGP_DEVICE, O_RDWR | O_CLOEXEC);
	if (gate < 0)
		fail("open " SGP_DEVICE);
	if (ioctl(gate, SGP_READY, &request) == 0 || errno != EPERM) {
		fprintf(stderr, "ordinary task was allowed to register as the helper\n");
		return 1;
	}
	counter_file = open(SGP_COUNTERS, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (counter_file < 0)
		fail("create " SGP_COUNTERS);
	own_counter_file = 1;
	if (fstat(counter_file, &counter_info) < 0)
		fail("stat " SGP_COUNTERS);
	if (counter_info.st_uid != 0) {
		fprintf(stderr, "counter file must belong to Guest root; mount a Guest tmpfs on /run\n");
		return 1;
	}
	if (ftruncate(counter_file, length) < 0)
		fail("size counters");
	counters = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, counter_file, 0);
	close(counter_file);
	if (counters == MAP_FAILED)
		fail("map counters");
	start_counters();
	wait_for_progress(initial);
	run_gate("release", SGP_RELEASE, SGP_RELEASED, 0, NO_BLOCKER);
	run_gate("abort", SGP_ABORT, SGP_ABORTED, 0, NO_BLOCKER);
	run_gate("helper SIGKILL", SGP_KILL_HELPER, SGP_HELPER_DIED, -EPIPE, NO_BLOCKER);
	run_gate("hold deadline", SGP_TIMEOUT, SGP_EXPIRED, -ETIMEDOUT, NO_BLOCKER);
	run_gate("uninterruptible blocker", SGP_RELEASE, SGP_FREEZER_FAILED, -EBUSY, D_STATE_BLOCKER);
	run_gate("pending FUSE lookup", SGP_RELEASE, SGP_FREEZER_FAILED, -EBUSY, FUSE_BLOCKER);
	run_gate("release after failure", SGP_RELEASE, SGP_RELEASED, 0, NO_BLOCKER);
	return 0;
}
