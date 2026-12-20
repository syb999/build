CC ?= gcc
STATIC ?= 0
CFLAGS ?= -O2 -Wall -Wextra -Wno-unused-parameter -std=gnu11
CFLAGS += $(shell pkg-config --cflags x11 xft 2>/dev/null)
ifeq ($(STATIC),1)
CFLAGS += -static
LDLIBS += $(shell pkg-config --static --libs x11 xft 2>/dev/null) -lpthread -lz
else
LDLIBS += $(shell pkg-config --libs x11 xft 2>/dev/null) -lpthread -lz
endif

all: zte-w600e5g-flasher

zte-w600e5g-flasher: zte-w600e5g-flasher.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

static:
	$(MAKE) clean
	$(MAKE) STATIC=1

clean:
	rm -f zte-w600e5g-flasher

.PHONY: all clean static
