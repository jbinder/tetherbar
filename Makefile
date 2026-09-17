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
	@echo "Next:  make companion   # build + install the on-phone app (phone attached)"
	@echo "       make enable      # autostart with the i3 session"

# The on-phone half. Needs the Android SDK build-tools + a platform jar
# (ANDROID_HOME) and the phone attached with USB debugging on.
companion: companion/tetherctl.apk
	./companion/install.sh

companion/tetherctl.apk: companion/AndroidManifest.xml \
		$(wildcard companion/src/dev/devj/tetherctl/*.java)
	./companion/build.sh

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
	rm -rf $(BIN) companion/build companion/tetherctl.apk

.PHONY: all release install companion enable disable uninstall clean
