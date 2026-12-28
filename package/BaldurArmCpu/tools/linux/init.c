/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Minimal Linux initramfs task for a diskless single-vCPU guest. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
    if (getpid() != 1) return 1;
    int log = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (log < 0) log = STDERR_FILENO;
    struct utsname u;
    struct sysinfo mem;
    if (uname(&u) || sysinfo(&mem) || mount("sysfs", "/sys", "sysfs", 0, NULL)) {
        dprintf(log, "guest init failed errno=%d\n", errno);
        goto done;
    }
    dprintf(log, "guest os=%s release=%s arch=%s pid=%d ram=%llu\n",
            u.sysname, u.release, u.machine, getpid(),
            (unsigned long long)mem.totalram * mem.mem_unit);
    pid_t pid = fork();
    if (!pid) {
        uint8_t data[1024];
        int fd = open("/sys/firmware/devicetree/base/chosen/baldur,input", O_RDONLY);
        ssize_t n = fd < 0 && errno == ENOENT ? 0 : read(fd, data, sizeof(data));
        if (n < 0) _exit(2);
        uint32_t crc = ~0u;
        for (ssize_t i = 0; i < n; ++i) {
            crc ^= data[i];
            for (int bit = 0; bit < 8; ++bit)
                crc = (crc >> 1) ^ ((crc & 1u) ? 0xedb88320u : 0);
        }
        if (usleep(10000)) _exit(3);
        dprintf(log, "guest child=%d input=%zd crc32=%08x\n", getpid(), n, ~crc);
        _exit(0);
    }
    int status;
    if (pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
        !WEXITSTATUS(status))
        dprintf(log, "guest init complete\n");
    else
        dprintf(log, "guest child failed\n");
done:
    reboot(RB_POWER_OFF);
    return 1;
}
