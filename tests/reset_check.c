/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Hardware reset regression check.
 *
 * Opens /dev/bpu_core0 (enabling the core), issues BPU_RESET on the open fd,
 * then runs one vendor inference while the fd stays open.  The framework
 * reset fallback disables/enables the core and toggles reset_control, which
 * clears the registers programmed by enable; the driver must restore them on
 * the next submission without requiring close/reopen.
 *
 * Build/run on the board:
 *   gcc -O2 -Isrc tests/reset_check.c -o reset_check
 *   ./reset_check [model_file]
 *
 * exit 0 pass, 1 fail, 2 skipped (no device / no model file).
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define BPU_IOC_MAGIC	'B'
#define BPU_RESET	_IOW(BPU_IOC_MAGIC, 4, uint16_t)

#define NODE		"/dev/bpu_core0"
#define MODEL		"/opt/hobot/model/x5/basic/mobilenetv2_224x224_nv12.bin"
#define EXEC		"/usr/sbin/hrt_model_exec"

static long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int main(int argc, char **argv)
{
	const char *model = argc > 1 ? argv[1] : MODEL;
	uint16_t cmd = 1;
	long long t0, t1;
	int fd, rc, status;
	pid_t pid;

	fd = open(NODE, O_RDWR);
	if (fd < 0) {
		printf("SKIP cannot open %s: %s\n", NODE, strerror(errno));
		return 2;
	}
	errno = 0;
	t0 = now_ms();
	rc = ioctl(fd, BPU_RESET, &cmd);
	t1 = now_ms();
	if (rc < 0) {
		printf("RESET %-53s FAIL %s\n", "BPU_RESET on an open core",
		       strerror(errno));
		close(fd);
		return 1;
	}
	printf("RESET %-53s PASS %lld ms\n", "BPU_RESET on an open core",
	       t1 - t0);

	if (access(model, R_OK) != 0) {
		printf("SKIP inference after reset: no model at %s\n", model);
		close(fd);
		return 2;
	}
	pid = fork();
	if (pid < 0) {
		perror("fork");
		close(fd);
		return 1;
	}
	if (pid == 0) {
		execl(EXEC, "hrt_model_exec", "perf", "--model_file", model,
		      "--frame_count", "5", (char *)NULL);
		_exit(127);
	}
	if (waitpid(pid, &status, 0) < 0) {
		perror("waitpid");
		close(fd);
		return 1;
	}
	rc = WIFEXITED(status) ? WEXITSTATUS(status) : 128;
	if (rc == 0) {
		printf("INFER %-53s PASS inference after reset on open fd\n",
		       "hrt_model_exec");
	} else {
		printf("INFER %-53s FAIL exit %d\n",
		       "hrt_model_exec after reset", rc);
	}
	close(fd);
	return rc == 0 ? 0 : 1;
}
