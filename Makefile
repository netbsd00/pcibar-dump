CFLAGS ?= -O2 -Wall -Wextra -Wpedantic
LDLIBS += -lncurses
STATIC_LDLIBS ?= -ltinfo

pcibar: pcibar.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

.PHONY: static clean
static: pcibar-static

pcibar-static: pcibar.c Makefile
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -static -o $@ $< $(LDLIBS) $(STATIC_LDLIBS)

clean:
	$(RM) pcibar pcibar-static
