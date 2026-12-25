#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void out_of_memory(void)
{
    fputs("out of memory\n", stderr);
    abort();
}

void *xmalloc(size_t size)
{
    void *p = malloc(size ? size : 1);
    if (!p)
        out_of_memory();
    return p;
}

void *xrealloc(void *p, size_t size)
{
    p = realloc(p, size ? size : 1);
    if (!p)
        out_of_memory();
    return p;
}

void *xcalloc(size_t count, size_t size)
{
    void *p = calloc(count ? count : 1, size ? size : 1);
    if (!p)
        out_of_memory();
    return p;
}

char *xstrdup(const char *s)
{
    size_t size = strlen(s) + 1;
    return memcpy(xcalloc(size, 1), s, size);
}

static void sb_reserve(strbuf *sb, size_t extra)
{
    if (extra >= SIZE_MAX / 2 - sb->len)
        out_of_memory();
    size_t need = sb->len + extra + 1;
    if (need <= sb->cap)
        return;
    size_t cap = sb->cap ? sb->cap : 64;
    while (cap < need)
        cap *= 2;
    sb->data = xrealloc(sb->data, cap);
    sb->cap = cap;
}

void sb_append(strbuf *sb, const char *data, size_t len)
{
    sb_reserve(sb, len);
    if (len)
        memcpy(sb->data + sb->len, data, len);
    sb->len += len;
    sb->data[sb->len] = '\0';
}

void sb_puts(strbuf *sb, const char *s)
{
    sb_append(sb, s, strlen(s));
}

void sb_putc(strbuf *sb, char c)
{
    sb_append(sb, &c, 1);
}

void sb_free(strbuf *sb)
{
    free(sb->data);
    *sb = (strbuf){0};
}

char *sb_take(strbuf *sb)
{
    sb_append(sb, "", 0);
    char *data = sb->data;
    *sb = (strbuf){0};
    return data;
}

/* One line per message, whatever the feed or the libraries put in it. */
PRINTF_LIKE(2, 0)
static void log_line(const char *level, const char *fmt, va_list args)
{
    char message[2048];
    vsnprintf(message, sizeof message, fmt, args);
    size_t len = strlen(message);
    while (len && message[len - 1] == '\n')
        message[--len] = '\0';
    for (size_t i = 0; i < len; i++) {
        if ((unsigned char)message[i] < ' ')
            message[i] = ' ';
    }
    char when[32] = "";
    time_t now = time(NULL);
    struct tm tm;
    if (gmtime_r(&now, &tm))
        strftime(when, sizeof when, "%Y-%m-%dT%H:%M:%SZ", &tm);
    fprintf(stderr, "%s %-5s %s\n", when, level, message);
}

#define DEFINE_LOG(name, level)     \
    void name(const char *fmt, ...) \
    {                               \
        va_list args;               \
        va_start(args, fmt);        \
        log_line(level, fmt, args); \
        va_end(args);               \
    }

DEFINE_LOG(log_info, "INFO")
DEFINE_LOG(log_warn, "WARN")
DEFINE_LOG(log_error, "ERROR")

/* The handler writes to a pipe that is never drained, so a signal arriving
 * just before poll() still wakes it. */
static int stop_pipe[2] = {-1, -1};
static volatile sig_atomic_t stop_flag;

static void on_signal(int sig)
{
    (void)sig;
    int saved = errno;
    stop_flag = 1;
    ssize_t ignored = write(stop_pipe[1], "x", 1);
    (void)ignored;
    errno = saved;
}

bool stop_init(void)
{
    if (pipe(stop_pipe) != 0)
        return false;
    for (int i = 0; i < 2; i++) {
        if (fcntl(stop_pipe[i], F_SETFL, O_NONBLOCK) == -1 ||
            fcntl(stop_pipe[i], F_SETFD, FD_CLOEXEC) == -1)
            return false;
    }
    struct sigaction sa = {0};
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = on_signal;
    if (sigaction(SIGTERM, &sa, NULL) != 0 || sigaction(SIGINT, &sa, NULL) != 0)
        return false;
    sa.sa_handler = SIG_IGN;
    return sigaction(SIGPIPE, &sa, NULL) == 0;
}

bool stop_requested(void)
{
    return stop_flag != 0;
}

bool stop_sleep(long seconds)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    int64_t deadline = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000 + (int64_t)seconds * 1000;
    while (!stop_requested()) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t left = deadline - ((int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000);
        if (left <= 0)
            return true;
        struct pollfd pfd = {.fd = stop_pipe[0], .events = POLLIN};
        poll(&pfd, 1, left > INT_MAX ? INT_MAX : (int)left);
    }
    return false;
}
