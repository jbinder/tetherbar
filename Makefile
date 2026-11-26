PREFIX  ?= $(HOME)/.local
BINDIR  ?= $(PREFIX)/bin
UNITDIR ?= $(HOME)/.config/systemd/user

CC      ?= cc
PKGS     = x11 cairo
CFLAGS  ?= -O2 -pipe -fno-plt
CFLAGS  += -std=c11 -Wall -Wextra -Wno-unused-parameter $(shell pkg-config --cflags $(PKGS))
LDFLAGS += -Wl,-O1,--as-needed
LDLIBS   = $(shell pkg-config --libs $(PKGS))

BIN = tetherbar
SRC = src/tetherbar.c

all: $(BIN)

$(BIN): $(SRC)
	$(CC) $(CFLAGS) -o $@ $(SRC) $(LDFLAGS) $(LDLIBS)

# Strip for the smallest possible resident footprint.
release: CFLAGS += -DNDEBUG
release: $(BIN)
	strip -s $(BIN)

install: $(BIN)
	install -Dm755 $(BIN) $(DESTDIR)$(BINDIR)/$(BIN)
	install -Dm644 systemd/tetherbar.service \
		$(DESTDIR)$(UNITDIR)/tetherbar.service
	@echo
	@echo "Installed $(BINDIR)/$(BIN)"
	@echo "Next:  make companion   # build + install the on-phone app (phone attached)"
	@echo "       make enable      # optional: autostart via systemd"

# The on-phone half. Needs the Android SDK build-tools + a platform jar
# (ANDROID_HOME) and the phone attached with USB debugging on.
companion: companion/tetherctl.apk
	./companion/install.sh

# Optional: keep Android's Wireless debugging on across Wi-Fi changes and
# reboots. Installs into Android user 0; see README.
companion-adb-wifi: companion/tetherctl.apk
	./companion/install-adb-wifi.sh

companion/tetherctl.apk: companion/AndroidManifest.xml \
		$(wildcard companion/src/dev/devj/tetherctl/*.java)
	./companion/build.sh

# Autostart: bind to graphical-session.target. Plain i3 never reaches it on its
# own; see README for a session target that pulls it up.
enable:
	systemctl --user daemon-reload
	systemctl --user enable --now tetherbar.service
	@systemctl --user --no-pager status tetherbar.service | head -n 5 || true

disable:
	systemctl --user disable --now tetherbar.service || true

uninstall: disable
	rm -f $(DESTDIR)$(BINDIR)/$(BIN) $(DESTDIR)$(UNITDIR)/tetherbar.service
	systemctl --user daemon-reload

clean:
	rm -rf $(BIN) companion/build companion/tetherctl.apk

.PHONY: all release install companion companion-adb-wifi enable disable uninstall clean
