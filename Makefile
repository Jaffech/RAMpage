CC      = gcc
CFLAGS  = -O2 -march=native -Wall -Wextra -std=c11
LDFLAGS = -lpthread -lm

WINCC      = x86_64-w64-mingw32-gcc
WINDRES    = x86_64-w64-mingw32-windres
WINOBJDUMP = x86_64-w64-mingw32-objdump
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

# Das Linux-Binary linkt musl statt glibc. Die libc.a der CachyOS-znver4-
# Repos ist selbst mit AVX-512 uebersetzt, und ihr Startup-Code
# (_dl_aux_init) laeuft vor main: alle statischen Linux-Releases 0.8.13 bis
# 0.12.0 starben auf Zen 3 sofort per SIGILL. DISTISA greift nur fuer den
# eigenen Code. musl hat keine solche Startup-Falle; die Stressschleifen
# rufen keine libc-Speicherfunktionen auf, die Tests laufen also identisch.
# Arch: pacman -S musl, Debian/Ubuntu: apt install musl-tools.
MUSLCC = musl-gcc

# musl bringt die Kernel-Header nicht mit (linux/input.h fuer den Buzzer):
# ein Build-Verzeichnis mit Symlinks auf die des Systems. Debian legt asm/
# unter dem Multiarch-Pfad ab.
KHDR = /usr/include
KASM = $(firstword $(wildcard $(KHDR)/asm $(KHDR)/x86_64-linux-gnu/asm))
KINC = .musl-kinc

# Wache gegen den Rueckfall: ein verteilbares Binary mit auch nur einem
# EVEX-codierten Befehl (AVX-512) stirbt auf Zen 1-3 und Intel ohne
# AVX-512 per SIGILL. 0x62 leitet im 64-Bit-Modus immer EVEX ein (BOUND
# gibt es dort nicht). $(call no_evex,<objdump>,<binary>)
EVEX_RE = ^\s+[0-9a-f]+:\t((26|2e|36|3e|64|65|67) )*62 [0-9a-f ]*\t\S
define no_evex
	@n=$$($(1) -d --insn-width=15 $(2) | grep -cP '$(EVEX_RE)'); \
	if [ "$$n" != 0 ]; then \
	  echo "ERROR: $(2) contains $$n AVX-512 (EVEX) instructions - would SIGILL on Zen 3"; \
	  rm -f $(2); exit 1; \
	fi
endef

TARGET   = rampage
SRC      = rampage.c
RC       = assets/rampage.rc
ICO      = assets/rampage.ico
MANIFEST = assets/rampage.manifest
DESKTOP  = assets/rampage.desktop
LOGO     = assets/RAMpage512.png
RES      = rampage_res.o
# Lizenztexte der statisch gelinkten Laufzeit, liegen als Ressource in der .exe
WINLIC   = misc/COPYING.MinGW-w64-runtime.txt misc/COPYING.winpthreads.txt

# Version aus rampage.c (#define RAMPAGE_VERSION "0.8.13"). Die beiden
# verteilbaren Binaries tragen Version und Plattform im Namen, damit ein
# heruntergeladenes Release eindeutig bleibt. Linux mit Suffix _linux: endet
# der Name auf ".0", halten Browser und Dateimanager ihn fuer eine Manpage.
VERSION   = $(shell sed -n 's/.*RAMPAGE_VERSION "\([0-9.]*\)".*/\1/p' $(SRC) | head -1)
LINUX_BIN = RAMpage_v$(VERSION)_linux
WIN_BIN   = RAMpage_v$(VERSION).exe

# Versionsangaben fuer die Dateieigenschaften der .exe (VERSIONINFO in
# rampage.rc). Windows verlangt dort zusaetzlich vier Zahlen: aus "0.12.2"
# wird 0,12,2,0.
comma  = ,
RCDEFS = -DRAMPAGE_VER=$(VERSION) -DRAMPAGE_EXE=$(WIN_BIN) \
         -DRAMPAGE_VER_NUM=$(subst .,$(comma),$(VERSION)),0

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
	@command -v $(MUSLCC) >/dev/null || { echo "ERROR: $(MUSLCC) not found (Arch: pacman -S musl, Debian/Ubuntu: apt install musl-tools)"; exit 1; }
	@test -n "$(KASM)" || { echo "ERROR: kernel headers not found under $(KHDR) (Arch: linux-api-headers, Debian/Ubuntu: linux-libc-dev)"; exit 1; }
	rm -rf $(KINC) && mkdir -p $(KINC)
	ln -s $(KHDR)/linux $(KHDR)/asm-generic $(KASM) $(KINC)/
	$(MUSLCC) $(DISTFLAGS) $(DISTISA) -isystem $(KINC) -o $@ $< $(LDFLAGS)
	rm -rf $(KINC)
	$(call no_evex,objdump,$@)
	@echo "Static Linux build OK: ./$@"

# --- Verteilbares Windows-Binary (Cross-Build inkl. Icon-Ressource) --------
windows: $(WIN_BIN)
	@rm -f $(RES)

$(RES): $(RC) $(ICO) $(MANIFEST) $(WINLIC) $(SRC)
	$(WINDRES) $(RCDEFS) $(RC) -O coff -o $@

$(WIN_BIN): $(SRC) $(RES)
	$(WINCC) $(DISTFLAGS) $(DISTISA) -o $@ $(SRC) $(RES) $(WINLDFLAGS)
	$(call no_evex,$(WINOBJDUMP),$@)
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
	rm -rf $(KINC)
