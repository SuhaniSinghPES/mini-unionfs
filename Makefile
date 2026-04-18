# Makefile for Mini-UnionFS
# Requires: libfuse3-dev  (Ubuntu: sudo apt install libfuse3-dev pkg-config)

CC      = gcc
TARGET  = mini_unionfs
SRC     = mini_unionfs.c

# pkg-config provides the correct -I and -D flags for FUSE 3
CFLAGS  = -Wall -Wextra -Wpedantic -g \
          $(shell pkg-config fuse3 --cflags)

LDFLAGS = $(shell pkg-config fuse3 --libs)

.PHONY: all clean test

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

# Run the automated test suite (binary must be built first)
test: $(TARGET)
	@chmod +x test_unionfs.sh
	@./test_unionfs.sh

clean:
	rm -f $(TARGET)
