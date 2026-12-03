#ifndef LOGBUF_H
#define LOGBUF_H
/*
 * Buffered, line-based logging to a FAT16 file (lesson 19).
 * Lines collect in RAM and reach the card with ONE fat16_append when
 *   - the next line would not fit (the buffer holds whole lines only), or
 *   - the oldest waiting line is max_age_ms old, or
 *   - logbuf_flush() is called (e.g. before switching off).
 * Time comes in as a parameter, so tests can simulate it.
 */
#include "fat16.h"
#include <stddef.h>
#include <stdint.h>

#ifndef LOGBUF_SIZE
#define LOGBUF_SIZE 512             /* at most this much is lost in a power cut */
#endif

typedef struct {
    fat16_t  *fs;
    char      path[64];
    char      buf[LOGBUF_SIZE];
    size_t    len;                  /* bytes waiting in buf                      */
    uint32_t  first_ms;             /* when the oldest waiting line arrived      */
    uint32_t  max_age_ms;           /* flush when that line is this old; 0 = off */
    uint32_t  lines, flushes, dropped;  /* statistics                            */
} logbuf_t;

/* Open `path` for logging; create it with `header` if it doesn't exist. */
int logbuf_open(logbuf_t *lb, fat16_t *fs, const char *path, const char *header,
                uint32_t max_age_ms);
/* Add one complete line (ending in '\n'). Returns -1 if a flush failed. */
int logbuf_line(logbuf_t *lb, const char *line, uint32_t now_ms);
/* Call regularly (e.g. every second): flushes data that has waited too long. */
int logbuf_poll(logbuf_t *lb, uint32_t now_ms);
/* Write everything that is waiting. Keeps the data if it fails. */
int logbuf_flush(logbuf_t *lb);
#endif
