/*
 * 用户态测试程序：读取按键事件
 *
 * 编译：
 *   arm-linux-gnueabihf-gcc -O2 -Wall -o keytest keytest.c
 *
 * 运行：
 *   ./keytest
 *   短按（<5 秒）   打印 SHORT
 *   按住 5 秒不松   打印 LONG（不必等松手）
 */

#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <errno.h>

#define KEY_EVT_SHORT   1
#define KEY_EVT_LONG    2

int main(int argc, char **argv)
{
    const char *dev = (argc > 1) ? argv[1] : "/dev/mykey";
    struct pollfd pfd;
    int fd;
    int n_short = 0;
    int n_long = 0;

    fd = open(dev, O_RDONLY);
    if (fd < 0) {
        perror("open");
        return 1;
    }
    printf("listening on %s\n", dev);
    printf("  short press (<5s) -> SHORT\n");
    printf("  hold 5s           -> LONG\n");

    for (;;) {
        unsigned char evt = 0;
        ssize_t n;
        int ret;

        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        ret = poll(&pfd, 1, -1);
        if (ret < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("poll");
            break;
        }
        if (!(pfd.revents & POLLIN)) {
            continue;
        }

        n = read(fd, &evt, sizeof(evt));
        if (n != (ssize_t)sizeof(evt)) {
            continue;
        }

        if (evt == KEY_EVT_SHORT) {
            n_short++;
            printf("SHORT  (short=%d long=%d)\n", n_short, n_long);
        } else if (evt == KEY_EVT_LONG) {
            n_long++;
            printf("LONG   (short=%d long=%d)\n", n_short, n_long);
        } else {
            printf("UNKNOWN event %u\n", evt);
        }
        fflush(stdout);
    }

    close(fd);
    return 0;
}
