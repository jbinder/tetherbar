PREFIX  ?= $(HOME)/.local
BINDIR  ?= $(PREFIX)/bin
UNITDIR ?= $(HOME)/.config/systemd/user

CC      ?= cc
PKGS     = x11 cairo
CFLAGS  ?= -O2 -pipe -fno-plt
CFLAGS  += -std=c11 -Wall -Wextra -Wno-unused-parameter $(shell pkg-config --cflags $(PKGS))
LDFLAGS += -Wl,-O1,--as-needed
LDLIBS   = $(shell pkg-config --libs $(PKGS))

BIN = hotspot-switcher
SRC = src/hotspot-switcher.c

all: $(BIN)

$(BIN): $(SRC)
	$(CC) $(CFLAGS) -o $@ $(SRC) $(LDFLAGS) $(LDLIBS)

# Strip for the smallest possible resident footprint.
release: CFLAGS += -DNDEBUG
release: $(BIN)
	strip -s $(BIN)

install: $(BIN)
	install -Dm755 $(BIN) $(DESTDIR)$(BINDIR)/$(BIN)
	install -Dm644 systemd/hotspot-switcher.service \
		$(DESTDIR)$(UNITDIR)/hotspot-switcher.service
	@echo
	@echo "Installed $(BINDIR)/$(BIN)"
	@echo "Next:  make enable      # autostart with the i3 session"

# Autostart: bind to graphical-session.target, which this machine's i3 config
# already pulls up via i3-session.target.
enable:
	systemctl --user daemon-reload
	systemctl --user enable --now hotspot-switcher.service
	@systemctl --user --no-pager status hotspot-switcher.service | head -n 5 || true

disable:
	systemctl --user disable --now hotspot-switcher.service || true

uninstall: disable
	rm -f $(DESTDIR)$(BINDIR)/$(BIN) $(DESTDIR)$(UNITDIR)/hotspot-switcher.service
	systemctl --user daemon-reload

clean:
	rm -f $(BIN)

.PHONY: all release install enable disable uninstall clean
