CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -Wno-unused-parameter -std=gnu11
CFLAGS += $(shell pkg-config --cflags x11 xft 2>/dev/null)
LDLIBS += $(shell pkg-config --libs x11 xft 2>/dev/null) -lpthread -lz

all: zte-w600e5g-flasher

zte-w600e5g-flasher: zte-w600e5g-flasher.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f zte-w600e5g-flasher

.PHONY: all clean
