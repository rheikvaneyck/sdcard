# sdcard — SD card over SPI in C (Raspberry Pi 3B)

Raw SD-card access in SPI mode via the Linux `spidev` driver. No external libraries.

## Layout
- `src/hal.h`    the platform interface: SPI transfer/speed/idle clocks, milliseconds, DOS time
- `src/hal_linux.c|h` hal.h on Linux: spidev ioctls, clock_gettime, localtime
- `src/sd.c|h`   SD protocol: init sequence, CID/CSD, single/multi-block read (CMD17/18) and write (CMD24/25), CRC7/CRC16, CMD59 CRC checking, CMD13 status
- `src/fat16.c|h` FAT16: mount, FAT chains, paths, long file names, ls / cat / chain, put, append, rm, mkdir, rmdir, check (fsck)
- `src/logbuf.c|h` buffered line logging: whole lines, flush when full or too old (lesson 19)
- `tests/test_lfn.c` unit tests for long-name decoding (`make test`, no card needed)
- `tests/test_fs.c` put/append/rm/mkdir/rmdir/check on a RAM disk, incl. crash injection (`tests/fake_sd.c` replaces the SD driver)
- `src/main.c`   `sdtool` CLI

## Portability (lesson 16)
`sd.c` and `fat16.c` use only `hal.h`, `<string.h>`, `<ctype.h>` and stdio for messages:
no malloc, no FILE* in the API (read/write callbacks), no clock calls.
Compile-time settings for small targets:

| Define | Default | Effect |
|--------|---------|--------|
| `FAT16_NAME_MAX` | 766 | bytes per UTF-8 long name in `fat16_dirent_t` (128 → entry shrinks 968 → 328 B) |
| `FAT16_IO_SECTORS` | 8 (Linux build: 64) | data buffer inside `fat16_t` (8 → 4 KB) |
| `FAT16_CHECK_DEPTH` | 16 | deepest directory nesting `check` descends into |

`make test` prints the stack high-water mark of each operation (stack painting).

## Raspberry Pi Pico (lesson 17)
The same `src/sd.c` and `src/fat16.c`, with `pico/hal_pico.c` instead of `hal_linux.c`.

| SD module | Pico pin | GPIO |
|-----------|----------|------|
| VCC  | 36 | 3V3(OUT) |
| GND  | 38 | GND |
| MISO | 21 | GP16 (SPI0 RX) |
| CS   | 22 | GP17 |
| SCK  | 24 | GP18 |
| MOSI | 25 | GP19 (SPI0 TX) |

    export PICO_SDK_PATH=~/pico/pico-sdk            # SDK 2.3.1
    cd pico && cmake -S . -B build && cmake --build build -j4
    # flash: hold BOOTSEL and plug into the Pi -- or, if sdpico already runs:
    python3 pico_term.py --bootsel                 # 1200 baud -> bootloader
    sudo mount /dev/sda1 /mnt/rp2 && sudo cp build/sdpico.uf2 /mnt/rp2/ && sudo umount /mnt/rp2
    python3 pico_term.py "ltcbi"                    # commands over /dev/ttyACM0
    # or interactively: screen /dev/ttyACM0  (keys i l t c b v h; writing: w a U L R)
    # U/L: 100 readings unbuffered/buffered with block-write counts; R: logger until a key

## Wiring on the Pi (lessons 1-16): SPI1, CS on GPIO17
Enabled in /boot/firmware/config.txt with `dtoverlay=spi1-1cs,cs0_pin=17` → `/dev/spidev1.0` (default device of sdtool).

| Reader | Pi pin | GPIO |
|--------|--------|------|
| VCC    | 1      | 3V3    |
| GND    | 6      | GND    |
| MOSI   | 38     | GPIO20 |
| MISO   | 35     | GPIO19 |
| SCK    | 40     | GPIO21 |
| CS     | 11     | GPIO17 |

```
  Raspberry Pi 3B - 40-pin header (excerpt)
  pin 1 is the square pad at the corner away from the USB ports

                 odd   even
 VCC    3V3 ->  [ 1]  [ 2]
                [ 3]  [ 4]
                [ 5]  [ 6] <- GND    GND
                 ..    ..
  CS  GPIO17 -> [11]  [12]
                 ..    ..
 MISO GPIO19 -> [35]  [36]
                [37]  [38] <- GPIO20 MOSI
                [39]  [40] <- GPIO21 SCLK


     SD card module
    +---------------+
    |           VCC |---------- pin 1   3V3
    |           GND |---------- pin 6   GND
    |          MISO |---------- pin 35  GPIO19  SPI1 MISO
    |          MOSI |---------- pin 38  GPIO20  SPI1 MOSI
    |           SCK |---------- pin 40  GPIO21  SPI1 SCLK
    |            CS |---------- pin 11  GPIO17  SPI1 CS (cs0_pin=17)
    |  +---------+  |
    |  | SD card |  |
    +--+---------+--+

  Powered from 3V3 (pin 1). Do not use 5V on a module without
  an on-board regulator: it would damage the card and the Pi.
```

## Alternative wiring (SPI0, 3.3 V only!)
| Reader | Pi pin | GPIO |
|--------|--------|------|
| VCC    | 1 (3V3) or 2 (5V if module has regulator) | |
| GND    | 6      | |
| MOSI   | 19     | GPIO10 |
| MISO   | 21     | GPIO9  |
| SCK    | 23     | GPIO11 |
| CS     | 24 (CE0 → /dev/spidev0.0) or 26 (CE1 → /dev/spidev0.1) | GPIO8 / GPIO7 |

## Build & run
    make
    ./build/sdtool -v info          # -v traces every command/R1
    ./build/sdtool mbr
    ./build/sdtool read 0
    ./build/sdtool fatinfo          # FAT16 boot sector + layout
    ./build/sdtool -a ls            # root directory, incl. deleted entries
    ./build/sdtool ls SYSTEM~1      # a subdirectory (8.3 names, any case)
    ./build/sdtool cat DATALOG.TXT  # print a file
    ./build/sdtool chain DATALOG.TXT  # its cluster chain in the FAT
    ./build/sdtool ls "System Volume Information"   # long names work in paths
    make test                       # unit tests
    ./build/sdtool bench 0 2048     # read speed: CMD17 vs CMD18 (read-only)
    ./build/sdtool wbench           # write speed: CMD24 vs CMD25 (writes ONLY LBA 16..111, restored)
    ./build/sdtool -s 25000000 dump 0 4096 > img   # reads at the card's 25 MHz maximum
    ./build/sdtool -d /dev/spidev0.1 -s 4000000 info

## Writing (changes the card!)
    ./build/sdtool dump 0 4096 > backup/card-lba0-4095.img   # backup first
    ./build/sdtool put notes.txt              # copy a local file to /
    ./build/sdtool put notes.txt SYSTEM~1     # ... or into a directory
    ./build/sdtool append more.txt notes.txt  # add more.txt's bytes to the end of notes.txt
    ./build/sdtool rm notes.txt               # delete a file
    ./build/sdtool mkdir LOGS/2026            # create a directory (parent must exist)
    ./build/sdtool rmdir LOGS/2026            # remove an EMPTY directory
    ./build/sdtool check                      # fsck-style consistency check (read-only)
    ./build/sdtool restore 0 < backup/card-lba0-4095.img     # roll back

## Init sequence (spec Part 1, §7.2.1)
1. ≥74 clocks at ≤400 kHz with CS high
2. CMD0 → R1 = 0x01 (idle, SPI mode)
3. CMD8 0x1AA → v2 card echoes 0xAA; illegal-cmd → v1 card
4. ACMD41 (HCS=1) repeated until R1 = 0x00
5. CMD58 → OCR; CCS bit 30 = SDHC/SDXC (block addressing)
6. CMD16 512 for byte-addressed cards
7. raise clock; CMD10/CMD9 read CID/CSD

## Ideas for next steps
- CMD18/CMD25 multi-block read/write
- CMD13 status decode, CMD59 CRC-on mode
- Parse FAT32 boot sector → list root directory
