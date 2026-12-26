#ifndef UTIL_H
#define UTIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__GNUC__)
#define PRINTF_LIKE(fmt, args) __attribute__((format(printf, fmt, args)))
#else
#define PRINTF_LIKE(fmt, args)
#endif

/* Growable, always NUL-terminated string. Zero-initialise before use. */
typedef struct {
    char *data;
    size_t len;
    size_t cap;
} strbuf;

void sb_append(strbuf *sb, const char *data, size_t len);
void sb_puts(strbuf *sb, const char *s);
void sb_putc(strbuf *sb, char c);
void sb_free(strbuf *sb);
/* Hands the buffer to the caller (never NULL) and resets sb. */
char *sb_take(strbuf *sb);

/* Allocation helpers: they abort the process when memory runs out. */
void *xmalloc(size_t size);
void *xrealloc(void *p, size_t size);
void *xcalloc(size_t count, size_t size);
char *xstrdup(const char *s);

void log_info(const char *fmt, ...) PRINTF_LIKE(1, 2);
void log_warn(const char *fmt, ...) PRINTF_LIKE(1, 2);
void log_error(const char *fmt, ...) PRINTF_LIKE(1, 2);

/* Milliseconds from an arbitrary start, unaffected by clock changes. */
int64_t monotonic_ms(void);

/* SIGTERM and SIGINT request a stop; sleeps and transfers then end early. */
bool stop_init(void);
bool stop_requested(void);
/* Returns false if the sleep was cut short by a stop request. */
bool stop_sleep(long seconds);

#endif
