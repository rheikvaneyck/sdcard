#ifndef FAKE_SD_H
#define FAKE_SD_H
#include <stdint.h>

/* A RAM disk that stands in for the SD card in tests. */
extern uint8_t  *fake_img;        /* fake_blocks * 512 bytes                 */
extern uint32_t  fake_blocks;
extern uint32_t  fake_nwrites;    /* number of sd_write_block calls          */
extern uint32_t  fake_write_log[8192];  /* LBA of each write, in order     */
extern int32_t   fake_fail_after; /* >= 0: that many more writes succeed, then the
                                     "power fails" and every later write is lost */
#endif
