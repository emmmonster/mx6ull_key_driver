/*
 * 用户态测试程序：阻塞等待按键事件
 *
 * 编译（在虚拟机上，用交叉工具链）：
 *   arm-linux-gnueabihf-gcc -O2 -Wall -o keytest keytest.c
 *
 * 跑（板子上）：
 *   ./keytest
 * 然后按板子上的 KEY1，每按一次打印一行。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <errno.h>

int main(int argc, char **argv)
{
    const char *dev = (argc > 1) ? argv[1] : "/dev/mykey";
    struct pollfd pfd;
    int fd;
    int count = 0;

    fd = open(dev, O_RDONLY);
    if (fd < 0) {
        perror("open");
        return 1;
    }
    printf("waiting for key on %s (Ctrl-C to quit)\n", dev);

    for (;;) {
        int ret;

        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        /* 无限等待，直到驱动唤醒 */
        ret = poll(&pfd, 1, -1);
        if (ret < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("poll");
            break;
        }

        if (pfd.revents & POLLIN) {
            int val = 0;
            ssize_t n = read(fd, &val, sizeof(val));

            if (n == (ssize_t)sizeof(val)) {
                count += val;
                printf("key event: +%d (total %d)\n", val, count);
                fflush(stdout);
            }
        }
    }

    close(fd);
    return 0;
}
