/*
 * sdpico (lessons 17, 18): the SD card driver and FAT16 code from the Pi,
 * running on a Raspberry Pi Pico. A small menu over USB serial.
 *
 * Wiring (SPI0):  GP16 = MISO (pin 21)   GP17 = CS   (pin 22)
 *                 GP18 = SCK  (pin 24)   GP19 = MOSI (pin 25)
 *                 3V3(OUT) = pin 36      GND = pin 38
 */
#include "fat16.h"
#include "hal_pico.h"
#include "logbuf.h"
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

/* A HardFault (crash) on either core is recorded here, and core 0 reports
 * it: the CPU pushed r0-r3, r12, LR, PC, xPSR, so frame[6] is the faulting
 * PC (lesson 19: that is how the stack-painting bug was found). */
static volatile uint32_t fault_core, fault_pc, fault_r0;

void __attribute__((used)) hardfault_c(uint32_t *frame)
{
    fault_pc = frame[6];
    fault_r0 = frame[0];
    fault_core = 1 + get_core_num();
    for (;;) tight_loop_contents();
}

void __attribute__((naked)) isr_hardfault(void)
{
    __asm volatile("mrs r0, msp\n"
                   "ldr r1, =hardfault_c\n"
                   "bx r1\n");
}

/* core 1 runs on this stack: 32 KB instead of the SDK's 2 KB default */
static uint32_t core1_stack[8192];

/* ---- stack painting on the target (lesson 16, now on real hardware) ---- */

/* Paint the UNUSED part of core 1's stack: everything below the current
 * stack pointer (lesson 19). Three rules, learnt the hard way:
 *  - read the real SP register, not the address of a local variable;
 *  - never inline: the caller's frame must lie entirely above our SP;
 *  - call nothing while painting: a callee's frame would lie below SP. */
static uintptr_t __attribute__((noinline)) paint_below_here(void)
{
    uintptr_t sp;
    __asm volatile("mov %0, sp" : "=r"(sp));
    uintptr_t words = (sp - 64 - (uintptr_t)core1_stack) / 4;   /* 64 bytes margin */
    for (uintptr_t i = 0; i < words; i++) core1_stack[i] = 0xA5A5A5A5u;
    return sp;
}

static size_t used_since(uintptr_t sp)
{
    const uint8_t *p = (const uint8_t *)core1_stack;
    while ((uintptr_t)p < sp && *p == 0xA5) p++;
    return sp - (uintptr_t)p;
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

/* ---- lesson 18: a real data logger ------------------------------------- */
#define LOGFILE "TEMPLOG.CSV"

/* Append ONE line "ms;temperature" to TEMPLOG.CSV; the first time, create
 * it with a header. Each call is a complete, crash-safe append. */
static int append_reading(void)
{
    char line[48];
    int t = temp_tenths();
    int len = snprintf(line, sizeof line, "%lu;%d.%d\n", (unsigned long)hal_millis(),
                       t / 10, t < 0 ? -t % 10 : t % 10);
    fat16_dirent_t d;
    fs.quiet = 1;                                          /* lesson 19: no "not found" */
    int exists = fat16_find(&fs, LOGFILE, &d) == 0;
    fs.quiet = 0;
    if (!exists) {
        static const char hdr[] = "ms_since_boot;temperature_C\n";
        struct mem_reader h = { hdr, sizeof hdr - 1 };
        if (fat16_put(&fs, "/", LOGFILE, mem_read, &h, sizeof hdr - 1) < 0) return -1;
    }
    struct mem_reader m = { line, (size_t)len };
    return fat16_append(&fs, LOGFILE, mem_read, &m, (uint32_t)len);
}

/* ---- lesson 19: buffered logging ----------------------------------------- */
static logbuf_t lb;
static const char LOGHDR[] = "ms_since_boot;temperature_C\n";

static void reading_line(char *line, size_t cap)
{
    int t = temp_tenths();
    snprintf(line, cap, "%lu;%d.%d\n", (unsigned long)hal_millis(), t / 10, t < 0 ? -t % 10 : t % 10);
}

/* 100 readings at 10 Hz, either one append each (U) or buffered (L). */
static void cmd_compare(int buffered)
{
    uint64_t w0 = sd.n_blocks_written;
    char line[48];
    if (buffered && logbuf_open(&lb, &fs, LOGFILE, LOGHDR, 5000) < 0) return;
    for (int i = 0; i < 100; i++) {
        if (buffered) {
            reading_line(line, sizeof line);
            if (logbuf_line(&lb, line, hal_millis()) < 0) break;
        } else if (append_reading() < 0) {
            break;
        }
        sleep_ms(100);
    }
    if (buffered) logbuf_flush(&lb);
    uint64_t w = sd.n_blocks_written - w0;
    printf("%s: 100 readings, %lu block writes (%.2f per reading)%s\n",
           buffered ? "buffered" : "unbuffered", (unsigned long)w, w / 100.0,
           buffered ? "" : "");
    if (buffered) printf("          %lu flushes\n", (unsigned long)lb.flushes);
}

/* A real logger: one reading per second, buffered, until a key is pressed. */
static void cmd_run(void)
{
    uint64_t w0 = sd.n_blocks_written;
    char line[48];
    if (logbuf_open(&lb, &fs, LOGFILE, LOGHDR, 10000) < 0) return;
    printf("logging once per second to %s, flushing at least every 10 s; any key stops\n",
           LOGFILE);
    uint32_t next = hal_millis();
    while (getchar_timeout_us(0) == PICO_ERROR_TIMEOUT) {
        uint32_t now = hal_millis();
        if ((int32_t)(now - next) >= 0) {                  /* wrap-safe "now >= next" */
            next += 1000;
            reading_line(line, sizeof line);
            printf("  %s", line);
            if (logbuf_line(&lb, line, now) < 0) printf("  (flush failed, will retry)\n");
        }
        logbuf_poll(&lb, now);
        sleep_ms(10);
    }
    logbuf_flush(&lb);
    printf("stopped: %lu lines, %lu flushes, %lu block writes\n", (unsigned long)lb.lines,
           (unsigned long)lb.flushes, (unsigned long)(sd.n_blocks_written - w0));
}

static void help(void)
{
    printf("\ncommands:  i info   l ls /   t cat DATALOG.TXT   c check   b read benchmark\n"
           "           v show " LOGFILE "   h help\n"
           "  WRITING (changes the card!):\n"
           "           w new log file PICOnnn.CSV   a append ONE reading to " LOGFILE "\n"
           "           U 100 readings at 10 Hz, unbuffered   L the same, buffered\n"
           "           R log once per second (buffered) until a key is pressed\n");
}

static void core1_main(void)
{
    adc_init();
    adc_set_temp_sensor_enabled(true);
    adc_select_input(4);                                   /* input 4 = temperature sensor */

    spi_pico_init(&spi, spi0, PIN_MISO, PIN_CS, PIN_SCK, PIN_MOSI, 400000);
    uintptr_t sp = paint_below_here();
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
        if (!mounted && strchr("ltcwavULR", ch)) { printf("no volume\n"); continue; }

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
        case 'a': append_reading(); break;
        case 'U': cmd_compare(0); break;
        case 'L': cmd_compare(1); break;
        case 'R': cmd_run(); break;
        case 'v': fat16_cat(&fs, LOGFILE, usb_write, NULL); break;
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
    for (int reported = 0;; ) {                            /* core 0: watch for crashes */
        sleep_ms(1000);
        if (fault_core && !reported) {
            printf("\n*** HardFault on core %lu at pc 0x%08lx (r0 0x%08lx)\n"
                   "*** look it up: arm-none-eabi-addr2line -f -e build/sdpico.elf 0x%08lx\n",
                   (unsigned long)fault_core - 1, (unsigned long)fault_pc,
                   (unsigned long)fault_r0, (unsigned long)fault_pc);
            reported = 1;
        }
    }
}
