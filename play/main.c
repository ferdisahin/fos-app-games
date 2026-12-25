/*
 * Games of a computer at home, on the TV: finds the computers, pairs with them, lists their games, and shows one
 * while it runs there. It speaks the protocol of Moonlight with Sunshine, through moonlight-common-c.
 *
 * FOS TV starts it like any app that draws its own pictures, see sdk/fos_screen.h. The words from FOS:
 *   add ADDRESS | pair KEY | cancel | forget KEY | wake KEY | apps KEY | quit KEY
 *   play KEY ID | end | pause 0/1 | players MASK | pad PLAYER BUTTONS LEFT RIGHT X Y X Y | remote BUTTONS | hands 0/1/2 | text TEXT
 * and what it tells:
 *   host KEY ONLINE PAIRED RUNNING NAME | gone KEY | none ADDRESS | pin KEY PIN | paired KEY 0/1 WHY
 *   app KEY ID NAME | listed KEY COUNT | art KEY ID | stage NUMBER | busy KEY ID | running WIDTH HEIGHT | poor 0/1 | ended WHY | closed KEY 0/1
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "play.h"

bool give(ScreenKind kind, int a, int b, int c, int d, const void *data, size_t length, const int *files, int count) {
    ScreenPacket packet = {.kind = kind, .a = a, .b = b, .c = c, .d = d};
    char control[CMSG_SPACE(sizeof(int) * 4)] = {0};
    if (length > sizeof(packet.text) || count > 4) return false;
    if (length) memcpy(packet.text, data, length);
    struct iovec part = {&packet, SCREEN_HEAD + length};
    struct msghdr message = {.msg_iov = &part, .msg_iovlen = 1};
    if (count) {
        message.msg_control = control;
        message.msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)count);
        struct cmsghdr *header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)count);
        memcpy(CMSG_DATA(header), files, sizeof(int) * (size_t)count);
    }
    return sendmsg(SCREEN_SOCKET, &message, MSG_NOSIGNAL) > 0;
}

void tell(const char *form, ...) {
    char text[600];
    va_list list;
    va_start(list, form);
    int length = vsnprintf(text, sizeof(text), form, list);
    va_end(list);
    if (length < 0) return;
    if (length >= (int)sizeof(text)) length = sizeof(text) - 1;
    give(SCREEN_TELL, 0, 0, 0, 0, text, (size_t)length, NULL, 0);
}

const char *data_place(void) {
    const char *place = getenv("FOS_TEST_DATA");
    return place ? place : "/data";
}

int64_t now_us(void) {
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (int64_t)time.tv_sec * 1000000 + time.tv_nsec / 1000;
}

bool test_reports(void) {
    return getenv("FOS_TEST_GAMES") != NULL;
}

int main(void) {
    static ScreenPacket packet;
    signal(SIGPIPE, SIG_IGN);
    fcntl(SCREEN_SOCKET, F_SETFD, FD_CLOEXEC);
    umask(077);
    if (!net_start()) {
        tell("ended key");
        return 1;
    }
    hosts_start();
    for (;;) {
        ssize_t size = recv(SCREEN_SOCKET, &packet, sizeof(packet) - 1, 0);
        if (size < 0 && errno == EINTR) continue;
        if (size < (ssize_t)SCREEN_HEAD) break;
        ((char *)&packet)[size] = '\0';
        if (packet.kind == SCREEN_SHOWN) video_shown(packet.a);
        if (packet.kind != SCREEN_DO) continue;
        char *value = strchr(packet.text, ' ');
        if (value) *value++ = '\0';
        else value = packet.text + strlen(packet.text);
        stream_word(packet.text, value);
        host_word(packet.text, value);
    }
    stream_end();
    _exit(0);
}
