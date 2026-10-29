CC      = gcc
CFLAGS  = -O2 -march=native -Wall -Wextra -std=c11
LDFLAGS = -lpthread -lm

WINCC      = x86_64-w64-mingw32-gcc
WINDRES    = x86_64-w64-mingw32-windres
WINLDFLAGS = -lpthread -lm -ladvapi32

# Gemeinsame Flags aller verteilbaren Binaries (Linux + Windows): voll
# statisch, gestrippt, eine einzige Datei ohne Laufzeitabhaengigkeit.
DISTFLAGS = -O2 -Wall -Wextra -std=c11 -static -s

# ISA-Level aller verteilbaren Binaries: x86-64-v3 (AVX2/FMA/BMI) - jedes
# Zen, Intel ab Haswell. Bewusst NICHT -march=native: ein auf Zen 5 gebautes
# Binary wuerde per SIGILL auf schwaecheren CPUs sterben.
#
# Bewusst auch KEIN zweiter AVX-512-Build (bis v0.8.12 gab es den): der
# komplette DRAM-Verkehr laeuft ueber handgeschriebene SSE2-Intrinsics
# (_mm_stream_si64/si32, _mm_clflush, Fences), die auf jedem ISA-Level zur
# identischen Instruktion compilieren, und alles darueber endet an der
# 64-Byte-Cacheline-Granularitaet - der Memory-Controller sieht dieselbe
# Line, dasselbe ACT, dieselbe Burst, egal ob die CPU sie mit 8x mov, 2x ymm
# oder 1x zmm befuellt hat. Gemessen ueber alle 30 Tests: kein Unterschied
# ausserhalb der Streuung. Der AVX-512-Build brachte also null Haerte, kostete
# aber zwei Artefakte je Release und das SIGILL-Risiko bei Fehlgriff.
DISTISA = -march=x86-64-v3

TARGET   = rampage
SRC      = rampage.c
RC       = assets/rampage.rc
ICO      = assets/rampage.ico
MANIFEST = assets/rampage.manifest
DESKTOP  = assets/rampage.desktop
LOGO     = assets/RAMpage512.png
RES      = rampage_res.o

# Version aus rampage.c (#define RAMPAGE_VERSION "0.8.13"). Die beiden
# verteilbaren Binaries tragen Version und Plattform im Namen, damit ein
# heruntergeladenes Release eindeutig bleibt.
VERSION   = $(shell sed -n 's/.*RAMPAGE_VERSION "\([0-9.]*\)".*/\1/p' $(SRC) | head -1)
LINUX_BIN = rampage_$(VERSION)_linux
WIN_BIN   = rampage_$(VERSION)_windows.exe

# User-lokale Desktop-Integration (kein root). PREFIX ueberschreibbar.
PREFIX  ?= $(HOME)/.local
BINDIR  = $(PREFIX)/bin
APPDIR  = $(PREFIX)/share/applications
ICONDIR = $(PREFIX)/share/icons/hicolor/512x512/apps

.PHONY: all windows static dist install uninstall clean check

all: $(TARGET)

# -march=native-Entwicklungsbuild, nicht verteilbar.
$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)
	@echo "Build OK: ./$(TARGET)"

# --- Verteilbares Linux-Binary ---------------------------------------------
static: $(LINUX_BIN)

$(LINUX_BIN): $(SRC)
	$(CC) $(DISTFLAGS) $(DISTISA) -o $@ $< $(LDFLAGS)
	@echo "Static Linux build OK: ./$@"

# --- Verteilbares Windows-Binary (Cross-Build inkl. Icon-Ressource) --------
windows: $(WIN_BIN)
	@rm -f $(RES)

$(RES): $(RC) $(ICO) $(MANIFEST)
	$(WINDRES) $(RC) -O coff -o $@

$(WIN_BIN): $(SRC) $(RES)
	$(WINCC) $(DISTFLAGS) $(DISTISA) -o $@ $(SRC) $(RES) $(WINLDFLAGS)
	@echo "Windows build OK: ./$@"

# Beide verteilbaren Binaries auf einen Schlag.
dist: static windows

# Installiert das statische Binary nach $(BINDIR)/rampage, das Logo als
# Themen-Icon und einen .desktop-Starter mit absolutem Exec-Pfad und
# Terminal=true - danach ist RAMpage im Anwendungsmenue und per Doppelklick
# startbar und oeffnet dabei ein Terminal. Rein user-lokal, kein root.
# "make uninstall" entfernt exakt diese drei Dateien wieder.
install: static
	install -Dm755 $(LINUX_BIN) $(BINDIR)/rampage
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

# Unit tests of the pure logic (Linux only, takes a second, touches no RAM).
# Includes rampage.c as a whole, so the static functions are reachable.
# Run it before the 30-test regression run; it does not replace that one.
TESTBIN = test/test_rampage

check: $(TESTBIN)
	./$(TESTBIN)

$(TESTBIN): test/test_rampage.c $(SRC)
	$(CC) $(CFLAGS) -o $@ test/test_rampage.c $(LDFLAGS)

clean:
	rm -f $(TARGET) $(LINUX_BIN) $(WIN_BIN) $(RES) $(TESTBIN)
