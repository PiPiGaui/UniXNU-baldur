/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Optional init for a one-shot command in the diskless Linux guest. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <unistd.h>

static int run(int log)
{
    if (mount("sysfs", "/sys", "sysfs", 0, NULL) ||
        mount("proc", "/proc", "proc", 0, NULL)) return 125;
    int fd = open("/sys/firmware/devicetree/base/chosen/baldur,input", O_RDONLY);
    char command[1025];
    if (fd < 0) return 125;
    ssize_t n = read(fd, command, sizeof(command));
    close(fd);
    if (n <= 0 || (size_t)n >= sizeof(command) || memchr(command, 0, n)) return 125;
    command[n] = 0;

    int p[2];
    if (pipe(p)) return 125;
    pid_t pid = fork();
    if (pid < 0) return 125;
    if (!pid) {
        close(p[0]);
        int nullfd = open("/dev/null", O_RDONLY);
        if (nullfd < 0 || dup2(nullfd, 0) < 0 || dup2(p[1], 1) < 0 || dup2(p[1], 2) < 0)
            _exit(126);
        close(p[1]);
        if (nullfd > 2) close(nullfd);
        char *env[] = {"HOME=/", "PATH=/bin", "LC_ALL=C", NULL};
        execle("/bin/sh", "sh", "-c", command, (char *)0, env);
        _exit(127);
    }
    close(p[1]);
    /* Coalesce small pipe writes before emitting a line. The persistent
     * console is text, the program's output may contain arbitrary bytes. */
    /* At most nine data lines and one exit line fit the default printk burst. */
    unsigned char buf[480];
    static const char hex[] = "0123456789abcdef";
    char line[2 * sizeof(buf) + 1];
    size_t used = 0, total = 0;
    do {
        n = read(p[0], buf + used, sizeof(buf) - used);
        if (n < 0) {
            if (errno == EINTR) continue;
            return 125;
        }
        used += n;
        if (used == sizeof(buf) || (!n && used)) {
            if (total + used > 4096) {
                dprintf(log, "baldur-cmd overflow\n");
                close(p[0]);
                return 125;
            }
            for (size_t i = 0; i < used; ++i) {
                line[i*2] = hex[buf[i] >> 4];
                line[i*2 + 1] = hex[buf[i] & 15];
            }
            line[used*2] = 0;
            if (dprintf(log, "baldur-data %s\n", line) < 0) return 125;
            total += used;
            used = 0;
        }
    } while (n);
    close(p[0]);
    int status;
    if (waitpid(pid, &status, 0) != pid) return 125;
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    dprintf(log, "baldur-exit %d %zu\n", code, total);
    return 0;
}

int main(void)
{
    if (getpid() != 1) return 1;
    int fd = open("/dev/null", O_RDWR);
    if (fd < 0) return 1;
    for (int i = 0; i < 3; ++i)
        if (dup2(fd, i) < 0) return 1;
    if (fd > 2) close(fd);
    int log = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (log >= 0 && run(log)) dprintf(log, "baldur-cmd failed\n");
    reboot(RB_POWER_OFF);
    return 1;
}
