PREFIX ?= /usr
CC ?= clang
CFLAGS ?= -O2
PKG_CONFIG ?= pkg-config
TINY386 ?= tiny386
WARN = -Wall -Wextra

SDL_CFLAGS := $(shell $(PKG_CONFIG) --cflags sdl3)
SDL_LIBS := $(shell $(PKG_CONFIG) --libs sdl3)
OBJS = main.o gdi.o user.o controls.o extra.o library.o sound.o

ifneq (,$(shell echo | $(CC) $(CFLAGS) -dM -E - | grep __i386__))
OBJS += native.o switch.o
CODE = -fno-pic
LINK = -no-pie
else
OBJS += emulated.o i386.o fpu.o
endif

all: tinywin16

tinywin16: $(OBJS)
	$(CC) $(CFLAGS) $(LINK) $(LDFLAGS) -o $@ $(OBJS) $(SDL_LIBS) -lm

%.o: %.c win16.h window.h stubs.h burnfont.h
	$(CC) -std=gnu11 $(CFLAGS) $(CODE) $(WARN) $(SDL_CFLAGS) -I$(TINY386) -c -o $@ $<

main.o: version.h

i386.o fpu.o: %.o: $(TINY386)/%.c
	sed 's/^#define dolog.*/#define dolog(...)/' $< | $(CC) $(CFLAGS) -fno-strict-aliasing -fwrapv -w -DI386_ENABLE_FPU -I$(TINY386) -x c -c -o $@ -

emulated.o: $(TINY386)/i386.c

tiny386/i386.c tiny386/fpu.c &:
	git submodule update --init tiny386

switch.o: switch.S
	$(CC) $(CFLAGS) -c -o $@ $<

install: tinywin16
	install -Dm755 tinywin16 $(DESTDIR)$(PREFIX)/bin/tinywin16
	install -Dm644 LICENSE $(DESTDIR)$(PREFIX)/share/licenses/tinywin16/LICENSE

clean:
	rm -f tinywin16 *.o

.PHONY: all install clean
