
#include "common.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int send_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len > 0) {
        /* 對方斷線時由 send 回報錯誤，避免觸發 SIGPIPE。 */
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

int recv_all(int fd, void *buf, size_t len)
{
    char *p = buf;
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

int send_line(int fd, const char *fmt, ...)
{
    char line[MAX_LINE];
    va_list ap;

    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
    va_end(ap);
    if (n < 0)
        return -1;
    if ((size_t)n > sizeof(line) - 2)   /* 預留換行和字串結尾的位置 */
        n = (int)sizeof(line) - 2;
    line[n++] = '\n';
    return send_all(fd, line, (size_t)n);
}

ssize_t recv_line(int fd, char *buf, size_t cap)
{
    size_t len = 0;
    for (;;) {
        char c;
        ssize_t n = recv(fd, &c, 1, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        if (c == '\n')
            break;
        if (c == '\r')
            continue;
        if (len + 1 >= cap)
            return -1;
        buf[len++] = c;
    }
    buf[len] = '\0';
    return (ssize_t)len;
}

int valid_perm(const char *s)
{
    if (s == NULL || strlen(s) != PERM_LEN)
        return 0;
    /* 每組權限的第一碼是讀，第二碼是寫。 */
    for (int i = 0; i < PERM_LEN; i++) {
        char want = (i % 2 == 0) ? 'r' : 'w';
        if (s[i] != want && s[i] != '-')
            return 0;
    }
    return 1;
}

int valid_filename(const char *s)
{
    size_t len = s ? strlen(s) : 0;
    if (len == 0 || len >= MAX_NAME || s[0] == '.')
        return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!isalnum(c) && c != '.' && c != '_' && c != '-')
            return 0;
    }
    return 1;
}
