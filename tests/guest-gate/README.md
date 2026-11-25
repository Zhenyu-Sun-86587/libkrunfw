# Guest freezer gate experiment

This opt-in Linux 6.18.60 experiment exercises the Guest userspace freezer
and its helper lifetime. It uses a built-in kthread to invoke Linux
`freeze_processes` and `thaw_processes` from the same task. The coordinator
uses `UMH_WAIT_EXEC` to launch one static helper from a fixed Guest path. The
helper opens and locks its code, stack and shared counter pages before
registering. Only that task and its registered address space can bypass the
PM userspace freezer. The exemption remains subject to cgroup freezing.
Other processes, including Guest root, cannot register as the helper or
inspect its memory through the ptrace permission check.

The device is a local test transport. The test reserves a session, and only
the pre-created helper receives the armed state. The coordinator thaws on
release, abort, helper exit or hold expiry. Failed kernel freezing thaws
within the upstream error path before the coordinator publishes the result.
Helper launch and registration happen before freezing. A stalled filesystem
during `UMH_WAIT_EXEC` may delay preparing the session while the rest of the
Guest continues to run.

## Build

Apply the libkrunfw patch series to Linux 6.18.60 and build the x86-64 test
Guest with `CONFIG_FREEZER=y` and `CONFIG_SMOLVM_GUEST_GATE_POC=y`. The harness
uses `CONFIG_FUSE_FS=y`, `CONFIG_PID_NS=y` and a mounted devtmpfs. Compile the
two static programs with the patched kernel source tree and a C toolchain
that provides static libc and the Linux UAPI headers.

```sh
tests/guest-gate/build.sh /path/to/patched/linux-6.18.60 /tmp/guest-gate
```

## Run in an isolated Guest

Boot the test kernel with two vCPUs. Mount procfs at `/proc` and a
Guest-owned tmpfs at `/run`. The helper requires the counter file created
there to belong to UID 0 as seen by the Guest. A host-UID-mapped virtiofs
directory can give that file the VMM user's UID. Copy both executables into
the Guest. The kernel looks up
the helper in its initial filesystem namespace, so install it in the Guest
system root.

```sh
install -m 0555 /path/to/smolvm-guest-gate-poc-helper /sbin/smolvm-guest-gate-poc-helper
/path/to/smolvm-guest-gate-poc-test
```

The harness runs as Guest root. It starts three independent counters pinned
across two CPUs, including one counter in a nested PID namespace. The helper
samples each counter over a 150 ms interval after arming. Release and abort
require that all counters stay fixed throughout the interval. Every case
requires that all counters advance after thaw.

The harness separately exercises SIGKILL to the helper, hold expiry, a task
in uninterruptible sleep, and a FUSE LOOKUP for which the userspace daemon
withholds its reply. The D-state and FUSE cases require a freezer error and
zero armed time. The FUSE case then releases the LOOKUP and waits for its
reply and unmount. A final release confirms another complete session after
the failures. Each line reports elapsed freeze and hold times in
nanoseconds from the Guest monotonic clock.

The experiment assumes a trusted test rootfs and helper. Its operational
scope is Guest userspace. Packet queues, kernel workers, device I/O, capture
and child activation require separate fencing and validation. The PoC
configuration is disabled by default and provides no strict-clone capability
evidence on its own.
