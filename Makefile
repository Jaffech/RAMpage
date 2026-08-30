CC      = gcc
CFLAGS  = -O2 -march=native -Wall -Wextra -std=c11
LDFLAGS = -lpthread -lm

WINCC      = x86_64-w64-mingw32-gcc
WINDRES    = x86_64-w64-mingw32-windres
WINCFLAGS  = -O2 -Wall -Wextra -std=c11 -static
WINLDFLAGS = -lpthread -lm -ladvapi32

# ISA-Baseline fuer das verteilbare Linux-Binary (make static / make install).
# Bewusst NICHT -march=native: ein auf Zen5 gebautes Binary wuerde per SIGILL
# auf AVX-512-losen CPUs (z.B. 5800X3D) sterben. x86-64-v3 = AVX2/FMA/BMI,
# laeuft auf allen Zen und Intel ab Haswell, gibt 256-bit-Stores.
DISTISA = -march=x86-64-v3

TARGET     = rampage
WIN_TARGET = rampage.exe
SRC        = rampage.c
RC         = assets/rampage.rc
ICO        = assets/rampage.ico
MANIFEST   = assets/rampage.manifest
DESKTOP    = assets/rampage.desktop
LOGO       = assets/RAMpage512.png
RES        = rampage_res.o

# Version aus rampage.c (#define RAMPAGE_VERSION "0.8.10") - das statische
# Linux-Binary heisst direkt rampage_<Version>_linux, Gegenstueck zur .exe.
VERSION      = $(shell sed -n 's/.*RAMPAGE_VERSION "\([0-9.]*\)".*/\1/p' $(SRC) | head -1)
LINUX_TARGET = rampage_$(VERSION)_linux

# User-lokale Desktop-Integration (kein root). PREFIX ueberschreibbar.
PREFIX  ?= $(HOME)/.local
BINDIR  = $(PREFIX)/bin
APPDIR  = $(PREFIX)/share/applications
ICONDIR = $(PREFIX)/share/icons/hicolor/512x512/apps

.PHONY: all windows static install uninstall clean

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)
	@echo "Build OK: ./$(TARGET)"

windows: $(WIN_TARGET)

$(RES): $(RC) $(ICO) $(MANIFEST)
	$(WINDRES) $(RC) -O coff -o $@

$(WIN_TARGET): $(SRC) $(RES)
	$(WINCC) $(WINCFLAGS) -o $@ $(SRC) $(RES) $(WINLDFLAGS)
	@rm -f $(RES)
	@echo "Windows build OK: ./$(WIN_TARGET)"

# Verteilbares Linux-Binary: voll statisch, gestrippt, eine einzige Datei
# ohne Laufzeitabhaengigkeit - das Gegenstueck zur im Repo liegenden .exe.
# Name traegt die Version, damit ein heruntergeladenes Release eindeutig
# bleibt und nicht mit dem unversionierten Entwicklungsbuild ./rampage
# kollidiert.
static: $(SRC)
	$(CC) -O2 $(DISTISA) -Wall -Wextra -std=c11 -static -s -o $(LINUX_TARGET) $< $(LDFLAGS)
	@echo "Static Linux build OK: ./$(LINUX_TARGET)"

# Installiert das statische Binary nach $(BINDIR)/rampage, das Logo als
# Themen-Icon und einen .desktop-Starter mit absolutem Exec-Pfad und
# Terminal=true - danach ist RAMpage im Anwendungsmenue und per Doppelklick
# startbar und oeffnet dabei ein Terminal. Rein user-lokal, kein root.
# "make uninstall" entfernt exakt diese drei Dateien wieder.
install: static
	install -Dm755 $(LINUX_TARGET) $(BINDIR)/rampage
	install -Dm644 $(LOGO) $(ICONDIR)/rampage.png
	install -dm755 $(APPDIR)
	sed -e 's|^Exec=.*|Exec=$(BINDIR)/rampage|' -e 's|^Icon=.*|Icon=rampage|' \
	    $(DESKTOP) > $(APPDIR)/rampage.desktop
	chmod 644 $(APPDIR)/rampage.desktop
	-update-desktop-database $(APPDIR) 2>/dev/null || true
	@echo "Installed to $(PREFIX). RAMpage is now in the application menu."

uninstall:
	rm -f $(BINDIR)/rampage $(APPDIR)/rampage.desktop $(ICONDIR)/rampage.png
	-update-desktop-database $(APPDIR) 2>/dev/null || true
	@echo "Removed RAMpage from $(PREFIX)."

clean:
	rm -f $(TARGET) $(WIN_TARGET) $(LINUX_TARGET) $(RES)
