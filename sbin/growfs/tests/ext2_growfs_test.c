/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Test driver for the portable ext2 growfs backend.
 * Not part of the growfs build: build manually with
 *   cc -O2 -I../ -o ext2_growfs_test ../ext2_growfs.c ext2_growfs_test.c
 * Usage: ext2_growfs_test <image> <target_bytes|0=device> [--dry-run]
 *        [--fail-after N] [--fail-sync]
 * Exit codes: 0 ok, 1 usage/plan-reject, 2 execute/commit I/O error.
 */

#include <sys/param.h>
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../ext2_growfs.h"

static int always_fail_sync;

static ssize_t
io_read(void *ctx, void *buf, size_t len, off_t off)
{
	return (pread(*(int *)ctx, buf, len, off));
}

static ssize_t
io_write(void *ctx, const void *buf, size_t len, off_t off)
{
	return (pwrite(*(int *)ctx, buf, len, off));
}

static int
io_sync(void *ctx)
{
	if (always_fail_sync)
		return (-1);
	return (fsync(*(int *)ctx));
}

int
main(int argc, char **argv)
{
	struct ext2_io io;
	struct ext2_plan *plan = NULL;
	struct stat st;
	uint64_t target, devbytes = 0;
	int fd, dry = 0, error;
	long fail_after = -1;

	if (argc < 3) {
		fprintf(stderr,
		    "usage: %s <image> <target_bytes> [--dry-run] "
		    "[--fail-after N] [--fail-sync]\n", argv[0]);
		return (1);
	}
	target = strtoull(argv[2], NULL, 0);
	for (int i = 3; i < argc; i++) {
		if (strcmp(argv[i], "--dry-run") == 0)
			dry = 1;
		else if (strcmp(argv[i], "--fail-after") == 0 && i + 1 < argc)
			fail_after = atol(argv[++i]);
		else if (strcmp(argv[i], "--fail-sync") == 0)
			always_fail_sync = 1;
		else {
			fprintf(stderr, "unknown arg %s\n", argv[i]);
			return (1);
		}
	}
	fd = open(argv[1], dry ? O_RDONLY : O_RDWR);
	if (fd < 0) { perror("open"); return (1); }
	if (fstat(fd, &st) != 0) { perror("fstat"); return (1); }
	devbytes = (uint64_t)st.st_size;

	io.ctx = &fd;
	io.pread = io_read;
	io.pwrite = io_write;
	io.sync = io_sync;

	error = ext2growplan(&io, target, devbytes, 1700000000u, &plan);
	if (error != 0) {
		printf("PLAN-REJECT errno=%d (%s)\n", error, strerror(error));
		close(fd);
		return (1);
	}
	ext2growplandump(plan, stdout);
	error = ext2growvalidate(plan);
	if (error != 0) {
		printf("VALIDATE-REJECT errno=%d (%s)\n", error,
		    strerror(error));
		ext2growplanfree(plan);
		close(fd);
		return (1);
	}
	if (dry) {
		printf("DRY-RUN OK (no writes)\n");
		ext2growplanfree(plan);
		close(fd);
		return (0);
	}
	plan->fail_after_writes = fail_after;
	plan->fail_sync = always_fail_sync;
	error = ext2growexecute(plan);
	if (error != 0) {
		printf("EXECUTE-FAIL errno=%d (%s) after %u writes\n",
		    error, strerror(error), plan->write_seq);
		ext2growplanfree(plan);
		close(fd);
		return (2);
	}
	printf("EXECUTE OK (%u writes)\n", plan->write_seq);
	error = ext2growcommit(plan);
	if (error != 0) {
		printf("COMMIT-FAIL errno=%d (%s) after %u writes\n",
		    error, strerror(error), plan->write_seq);
		ext2growplanfree(plan);
		close(fd);
		return (2);
	}
	printf("COMMIT OK (%u writes)\n", plan->write_seq);
	ext2growplanfree(plan);
	close(fd);
	return (0);
}
