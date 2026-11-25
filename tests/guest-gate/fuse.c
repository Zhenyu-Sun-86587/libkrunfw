// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <unistd.h>

#include "fuse.h"

static char mountpoint[] = "/run/smolvm-gate-fuse-XXXXXX";
static int device = -1;
static int release_pipe[2] = { -1, -1 };
static int ready_pipe[2] = { -1, -1 };
static pid_t server_pid;
static pid_t client_pid;
static bool directory_created;
static bool mounted;

static void close_fd(int *fd)
{
	if (*fd >= 0) {
		close(*fd);
		*fd = -1;
	}
}

static int serve_pending_request(void)
{
	unsigned char data[FUSE_MIN_READ_BUFFER] __attribute__((aligned(8)));
	struct fuse_in_header *request = (void *)data;

	for (;;) {
		struct fuse_out_header response;
		ssize_t count = read(device, data, sizeof(data));

		if (count < (ssize_t)sizeof(*request))
			return 1;
		response = (struct fuse_out_header){ .len = sizeof(response), .unique = request->unique };
		switch (request->opcode) {
		case FUSE_INIT: {
			struct {
				struct fuse_out_header header;
				struct fuse_init_out init;
			} reply = {
				.header = response,
				.init = { .major = FUSE_KERNEL_VERSION, .minor = 23,
					  .max_write = 4096, .time_gran = 1 },
			};
			reply.header.len = sizeof(reply);
			if (write(device, &reply, sizeof(reply)) != sizeof(reply))
				return 1;
			continue;
		}
		case FUSE_FORGET:
		case FUSE_BATCH_FORGET:
			continue;
		case FUSE_LOOKUP: {
			char release;
			if (write(ready_pipe[1], "r", 1) != 1 || read(release_pipe[0], &release, 1) != 1)
				return 1;
			response.error = -ENOENT;
			if (write(device, &response, sizeof(response)) != sizeof(response))
				return 1;
			return 0;
		}
		default:
			response.error = -ENOSYS;
			if (write(device, &response, sizeof(response)) != sizeof(response))
				return 1;
		}
	}
}

int start_fuse_request(void)
{
	char options[128], pending[128], ready;
	struct pollfd notice;

	if (!mkdtemp(mountpoint))
		return -1;
	directory_created = true;
	device = open("/dev/fuse", O_RDWR | O_CLOEXEC);
	if (device < 0 || pipe2(release_pipe, O_CLOEXEC) < 0 || pipe2(ready_pipe, O_CLOEXEC) < 0)
		return -1;
	snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=0,group_id=0", device);
	if (mount("smolvm-gate-poc", mountpoint, "fuse", MS_NOSUID | MS_NODEV, options) < 0)
		return -1;
	mounted = true;

	server_pid = fork();
	if (server_pid < 0)
		return -1;
	if (server_pid == 0) {
		close_fd(&release_pipe[1]);
		close_fd(&ready_pipe[0]);
		_exit(serve_pending_request());
	}
	close_fd(&release_pipe[0]);
	close_fd(&ready_pipe[1]);
	close_fd(&device);

	client_pid = fork();
	if (client_pid < 0)
		return -1;
	if (client_pid == 0) {
		close_fd(&release_pipe[1]);
		close_fd(&ready_pipe[0]);
		snprintf(pending, sizeof(pending), "%s/pending", mountpoint);
		_exit(open(pending, O_RDONLY | O_CLOEXEC) < 0 && errno == ENOENT ? 0 : 1);
	}

	notice = (struct pollfd){ .fd = ready_pipe[0], .events = POLLIN };
	if (poll(&notice, 1, 3000) != 1 || read(ready_pipe[0], &ready, 1) != 1) {
		errno = ETIMEDOUT;
		return -1;
	}
	close_fd(&ready_pipe[0]);
	return 0;
}

static int wait_for_success(pid_t *pid)
{
	int status;

	if (waitpid(*pid, &status, 0) != *pid)
		return -1;
	*pid = 0;
	if (!WIFEXITED(status) || WEXITSTATUS(status)) {
		errno = EIO;
		return -1;
	}
	return 0;
}

int finish_fuse_request(void)
{
	if (write(release_pipe[1], "r", 1) != 1)
		return -1;
	close_fd(&release_pipe[1]);
	if (wait_for_success(&server_pid) < 0 || wait_for_success(&client_pid) < 0)
		return -1;
	if (umount2(mountpoint, MNT_DETACH) < 0)
		return -1;
	mounted = false;
	if (rmdir(mountpoint) < 0)
		return -1;
	directory_created = false;
	return 0;
}

void cleanup_fuse_request(void)
{
	close_fd(&release_pipe[0]);
	close_fd(&release_pipe[1]);
	close_fd(&ready_pipe[0]);
	close_fd(&ready_pipe[1]);
	close_fd(&device);
	if (server_pid > 0) {
		kill(server_pid, SIGKILL);
		waitpid(server_pid, NULL, 0);
	}
	if (mounted)
		umount2(mountpoint, MNT_FORCE | MNT_DETACH);
	if (client_pid > 0) {
		kill(client_pid, SIGKILL);
		waitpid(client_pid, NULL, 0);
	}
	if (directory_created)
		rmdir(mountpoint);
}
