CC      = gcc
# tuned for the machine that builds it (-march=native)
OPT     = -O2 -march=native -flto -fno-plt -D_FORTIFY_SOURCE=3 -fstack-protector-strong
# make STRIP= keeps the symbols
STRIP   = -s
WARN    = -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes
PKGS    = fontconfig xft x11 x11-xcb xcb xcb-keysyms xcb-cursor
ifneq ($(shell pkg-config --exists $(PKGS) && echo ok),ok)
$(error missing development files, check: pkg-config --print-errors --exists $(PKGS))
endif
CFLAGS  = $(WARN) $(OPT) -MMD -MP $(shell pkg-config --cflags $(PKGS))
LDFLAGS = -Wl,-O1,--as-needed $(STRIP)
LDLIBS  = $(shell pkg-config --libs $(PKGS))
OBJS    = wm.o client.o keys.o layout.o navigator.o pointer.o props.o
PREFIX  = /usr/local

Iv_wm: $(OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

%.o: %.c Makefile
	$(CC) $(CFLAGS) -c $<

-include $(OBJS:.o=.d)

# memory and undefined-behaviour checks: make debug
debug: clean
	$(MAKE) Iv_wm STRIP= OPT="-O1 -g3 -fno-omit-frame-pointer -fsanitize=address,undefined"

# static analysis: make analyze
analyze: clean
	$(MAKE) Iv_wm OPT="-O1 -fanalyzer"

# profile-guided build: 'make pgo', use that Iv_wm for a normal session, quit it, 'make pgo-use'
pgo: clean
	$(MAKE) Iv_wm OPT="$(OPT) -fprofile-generate" STRIP=

pgo-use:
	rm -f Iv_wm $(OBJS)
	$(MAKE) Iv_wm OPT="$(OPT) -fprofile-use -fprofile-partial-training"

# needs root: sudo make install
install: Iv_wm
	install -Dm755 Iv_wm $(DESTDIR)$(PREFIX)/bin/Iv_wm
	install -Dm644 Iv_wm.desktop $(DESTDIR)/usr/share/xsessions/Iv_wm.desktop

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/Iv_wm $(DESTDIR)/usr/share/xsessions/Iv_wm.desktop

clean:
	rm -f Iv_wm $(OBJS) $(OBJS:.o=.d) *.gcda

.PHONY: install uninstall clean debug analyze pgo pgo-use
