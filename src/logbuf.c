/*
 * Buffered logging (lesson 19): many small lines -> few, larger appends.
 * Every flush is one fat16_append (lesson 18), so a power cut leaves the
 * file ending after some complete flush -- and flushes contain whole lines.
 */
#include "logbuf.h"
#include <stdio.h>
#include <string.h>

struct mem { const char *p; size_t left; };

static size_t mem_read(void *ctx, uint8_t *buf, size_t n)
{
    struct mem *m = ctx;
    if (n > m->left) n = m->left;
    memcpy(buf, m->p, n);
    m->p += n;
    m->left -= n;
    return n;
}

static int append_raw(logbuf_t *lb, const char *p, size_t n)
{
    struct mem m = { p, n };
    return fat16_append(lb->fs, lb->path, mem_read, &m, (uint32_t)n);
}

int logbuf_open(logbuf_t *lb, fat16_t *fs, const char *path, const char *header,
                uint32_t max_age_ms)
{
    memset(lb, 0, sizeof *lb);
    if (strlen(path) >= sizeof lb->path) return -1;
    strcpy(lb->path, path);
    lb->fs = fs;
    lb->max_age_ms = max_age_ms;

    fat16_dirent_t d;
    fs->quiet = 1;                                     /* "not found" is fine here */
    int exists = fat16_find(fs, path, &d) == 0;
    fs->quiet = 0;
    if (exists) return 0;                              /* keep appending to it */

    char dir[64] = "";                                 /* "a/b/x.csv" -> "a/b", "x.csv" */
    const char *name = path, *slash = strrchr(path, '/');
    if (slash) {
        memcpy(dir, path, (size_t)(slash - path));
        dir[slash - path] = '\0';
        name = slash + 1;
    }
    if (!header) header = "";
    struct mem m = { header, strlen(header) };
    return fat16_put(fs, dir, name, mem_read, &m, (uint32_t)m.left);
}

int logbuf_flush(logbuf_t *lb)
{
    if (lb->len == 0) return 0;
    if (append_raw(lb, lb->buf, lb->len) < 0) return -1;   /* data stays in buf */
    lb->len = 0;
    lb->flushes++;
    return 0;
}

int logbuf_poll(logbuf_t *lb, uint32_t now_ms)
{
    /* unsigned difference: correct across the 49-day wraparound (lesson 16) */
    if (lb->len > 0 && lb->max_age_ms > 0 && now_ms - lb->first_ms >= lb->max_age_ms)
        return logbuf_flush(lb);
    return 0;
}

int logbuf_line(logbuf_t *lb, const char *line, uint32_t now_ms)
{
    size_t n = strlen(line);
    lb->lines++;
    if (lb->len + n > sizeof lb->buf && logbuf_flush(lb) < 0) {
        lb->dropped++;                     /* no room and the card failed: drop the NEW line, */
        return -1;                         /* keep the older ones for the next attempt        */
    }
    if (n > sizeof lb->buf) return append_raw(lb, line, n);   /* longer than the buffer */
    if (lb->len == 0) lb->first_ms = now_ms;
    memcpy(lb->buf + lb->len, line, n);
    lb->len += n;
    if (lb->len == sizeof lb->buf) return logbuf_flush(lb);   /* exactly full */
    return logbuf_poll(lb, now_ms);
}
