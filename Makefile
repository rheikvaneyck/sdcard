CC      ?= gcc
CFLAGS  ?= -std=c11 -Wall -Wextra -Wpedantic -O2 -g
CFLAGS  += -D_DEFAULT_SOURCE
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
test: build/test_lfn
	./build/test_lfn

build/test_lfn: tests/test_lfn.c src/fat16.c src/*.h build/sd.o build/spi.o | build
	$(CC) $(CFLAGS) -o $@ tests/test_lfn.c build/sd.o build/spi.o

clean:
	rm -rf build

.PHONY: all clean test
