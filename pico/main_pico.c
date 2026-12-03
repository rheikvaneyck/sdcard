/*
 * sdpico (lesson 17): the SD card driver and FAT16 code from the Pi,
 * running on a Raspberry Pi Pico. A small menu over USB serial.
 *
 * Wiring (SPI0):  GP16 = MISO (pin 21)   GP17 = CS   (pin 22)
 *                 GP18 = SCK  (pin 24)   GP19 = MOSI (pin 25)
 *                 3V3(OUT) = pin 36      GND = pin 38
 */
#include "fat16.h"
#include "hal_pico.h"
#include "sd.h"
#include "hardware/adc.h"
#include "pico/multicore.h"
#include "pico/stdlib.h"
#include <stdio.h>
#include <string.h>

#define PIN_MISO 16
#define PIN_CS   17
#define PIN_SCK  18
#define PIN_MOSI 19
#define FAST_HZ  20000000u          /* the card allows 25 MHz; the divider rounds down */

/* Everything big is static: sizes are known at link time (lesson 16). */
static spi_t   spi;
static sd_t    sd;
static fat16_t fs;
static int     mounted;
static uint8_t check_work[65536 / 8];            /* enough bitmap for any FAT16 volume */
static uint8_t big[64 * SD_BLOCK_SIZE];          /* benchmark buffer, 32 KB */

/* core 1 runs on this stack: 32 KB instead of the SDK's 2 KB default */
static uint32_t core1_stack[8192];

/* ---- stack painting on the target (lesson 16, now on real hardware) ---- */

static uint8_t *paint_below_here(void)
{
    volatile uint8_t here;
    uint8_t *sp = (uint8_t *)&here;
    uint8_t *bottom = (uint8_t *)core1_stack;
    memset(bottom, 0xA5, (size_t)(sp - 128 - bottom));     /* leave our own frame alone */
    return sp;
}

static size_t used_since(const uint8_t *sp)
{
    const uint8_t *p = (const uint8_t *)core1_stack;
    while (p < sp && *p == 0xA5) p++;
    return (size_t)(sp - p);
}

/* ---- data callbacks: the fat16 library never sees a FILE* ------------- */

static int usb_write(void *ctx, const uint8_t *buf, size_t n)
{
    (void)ctx;
    for (size_t i = 0; i < n; i++) putchar(buf[i]);
    return 0;
}

struct mem_reader { const char *p; size_t left; };

static size_t mem_read(void *ctx, uint8_t *buf, size_t n)
{
    struct mem_reader *m = ctx;
    if (n > m->left) n = m->left;
    memcpy(buf, m->p, n);
    m->p += n;
    m->left -= n;
    return n;
}

/* ---- commands ------------------------------------------------------------ */

static void cmd_info(void)
{
    const char *type = sd.type == SD_V2_SDHC ? "SDHC/SDXC (block addressed)"
                     : sd.type == SD_V2_SDSC ? "SD v2 SDSC (byte addressed)" : "SD v1 SDSC";
    printf("card    : %s, %.2f GB, product '%.5s'\n", type,
           (double)sd.capacity_bytes / 1e9, (const char *)&sd.cid[3]);
    printf("SPI     : %.2f MHz (asked for %.0f), CRC check (CMD59) %s\n",
           spi.speed_hz / 1e6, FAST_HZ / 1e6, sd.crc_on ? "on" : "OFF");
    if (mounted) {
        printf("volume  : FAT16, %u clusters of %u KiB, partition at LBA %u\n",
               (unsigned)fs.cluster_count, fs.sectors_per_cluster / 2u, (unsigned)fs.part_lba);
    }
    printf("RAM     : fat16_t %u B, sd_t %u B, check bitmap %u B, stack %u B\n",
           (unsigned)sizeof fs, (unsigned)sizeof sd, (unsigned)sizeof check_work,
           (unsigned)sizeof core1_stack);
}

static void cmd_bench(void)
{
    uint32_t n = 1024;                                     /* 512 KB from the start */
    uint64_t t0 = time_us_64();
    for (uint32_t i = 0; i < n; i++)
        if (sd_read_block(&sd, i, big) < 0) return;
    uint64_t t1 = time_us_64();
    for (uint32_t i = 0; i < n; i += 64)
        if (sd_read_blocks(&sd, i, 64, big) < 0) return;
    uint64_t t2 = time_us_64();
    printf("CMD17, 1 block per command  : %5.0f KB/s\n", n * 512.0 / 1024.0 / ((t1 - t0) / 1e6));
    printf("CMD18, 64 blocks per command: %5.0f KB/s\n", n * 512.0 / 1024.0 / ((t2 - t1) / 1e6));
}

/* The RP2040's built-in temperature sensor, in tenths of a degree. */
static int temp_tenths(void)
{
    float v = adc_read() * 3.3f / 4096.0f;                 /* 12-bit ADC, 3.3 V reference */
    return (int)((27.0f - (v - 0.706f) / 0.001721f) * 10.0f);   /* RP2040 datasheet formula */
}

static void cmd_write_log(void)
{
    static char text[2048];
    size_t len = (size_t)snprintf(text, sizeof text, "ms_since_boot;temperature_C\n");
    for (int i = 0; i < 20; i++) {                         /* 20 readings, 100 ms apart */
        int t = temp_tenths();
        len += (size_t)snprintf(text + len, sizeof text - len, "%lu;%d.%d\n",
                                (unsigned long)hal_millis(), t / 10, t < 0 ? -t % 10 : t % 10);
        sleep_ms(100);
    }
    char name[16];
    fat16_dirent_t d;
    for (int n = 1; n < 1000; n++) {                       /* first unused PICOnnn.CSV */
        snprintf(name, sizeof name, "PICO%03d.CSV", n);
        if (fat16_find(&fs, name, &d) < 0) break;
    }
    struct mem_reader m = { text, len };
    if (fat16_put(&fs, "/", name, mem_read, &m, (uint32_t)len) == 0)
        printf("logged 20 temperature readings to %s\n", name);
}

static void help(void)
{
    printf("\ncommands:  i info   l ls /   t cat DATALOG.TXT   c check   b read benchmark\n"
           "           w WRITE a temperature log file (changes the card!)   h help\n");
}

static void core1_main(void)
{
    adc_init();
    adc_set_temp_sensor_enabled(true);
    adc_select_input(4);                                   /* input 4 = temperature sensor */

    spi_pico_init(&spi, spi0, PIN_MISO, PIN_CS, PIN_SCK, PIN_MOSI, 400000);
    uint8_t *sp = paint_below_here();
    int rc = sd_init(&sd, &spi, FAST_HZ);
    if (rc < 0) {
        printf("sd_init failed at %.1f MHz, retrying at 4 MHz\n", FAST_HZ / 1e6);
        rc = sd_init(&sd, &spi, 4000000);
    }
    if (rc == 0) {
        printf("card initialised (stack used: %u bytes)\n", (unsigned)used_since(sp));
        mounted = fat16_mount(&fs, &sd) == 0;
        if (!mounted) printf("no FAT16 volume found\n");
    } else {
        printf("no card: check the wiring, then reset the Pico\n");
    }
    cmd_info();
    help();

    for (;;) {
        int ch = getchar_timeout_us(1000000);
        if (ch == PICO_ERROR_TIMEOUT || ch == '\r' || ch == '\n') continue;
        if (rc != 0 && ch != 'h') { printf("no card\n"); continue; }
        if (!mounted && strchr("ltcw", ch)) { printf("no volume\n"); continue; }

        sp = paint_below_here();
        uint64_t t0 = time_us_64();
        fat16_check_t r;
        switch (ch) {
        case 'i': cmd_info(); break;
        case 'l': fat16_list(&fs, "/", 0); break;
        case 't': fat16_cat(&fs, "DATALOG.TXT", usb_write, NULL); break;
        case 'c': fat16_check(&fs, &r, 1, check_work, sizeof check_work); break;
        case 'b': cmd_bench(); break;
        case 'w': cmd_write_log(); break;
        default:  help(); continue;
        }
        printf("[%c: %.1f ms, stack used %u bytes]\n", ch, (time_us_64() - t0) / 1000.0,
               (unsigned)used_since(sp));
    }
}

int main(void)
{
    stdio_init_all();
    while (!stdio_usb_connected()) sleep_ms(100);          /* wait for a terminal */
    sleep_ms(200);
    printf("\nsdpico - SD card over SPI on a Raspberry Pi Pico (lesson 17)\n");

    /* Core 1 does all the work, on our 32 KB stack. Core 0 only keeps
     * USB alive (its interrupts run here). */
    multicore_launch_core1_with_stack(core1_main, core1_stack, sizeof core1_stack);
    for (;;) sleep_ms(1000);
}
