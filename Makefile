CC      ?= gcc
CFLAGS  ?= -std=c11 -Wall -Wextra -Wpedantic -O2 -g
CFLAGS  += -D_DEFAULT_SOURCE -DFAT16_IO_SECTORS=64
SRC     := $(wildcard src/*.c)
OBJ     := $(SRC:src/%.c=build/%.o)
BIN     := build/sdtool

all: $(BIN)

$(BIN): $(OBJ)
	$(CC) $(CFLAGS) -o $@ $^

build/%.o: src/%.c src/*.h | build
	$(CC) $(CFLAGS) -c -o $@ $<

build:
	mkdir -p build

# Unit tests: run on the Pi without touching the SD card.
test: build/test_lfn build/test_fs
	./build/test_lfn
	./build/test_fs

# test_fs replaces the real SD driver with a RAM disk (tests/fake_sd.c)
build/test_fs: tests/test_fs.c tests/fake_sd.c tests/fake_sd.h src/fat16.c src/logbuf.c src/*.h | build
	$(CC) $(CFLAGS) -pthread -o $@ tests/test_fs.c tests/fake_sd.c src/fat16.c src/logbuf.c

build/test_lfn: tests/test_lfn.c src/fat16.c src/*.h build/sd.o build/hal_linux.o | build
	$(CC) $(CFLAGS) -o $@ tests/test_lfn.c build/sd.o build/hal_linux.o

# Lesson 1: send CMD0 and print what comes back
probe: build/probe
build/probe: experiments/probe.c build/hal_linux.o src/hal.h src/hal_linux.h | build
	$(CC) $(CFLAGS) -o $@ experiments/probe.c build/hal_linux.o

clean:
	rm -rf build

.PHONY: all clean test probe
