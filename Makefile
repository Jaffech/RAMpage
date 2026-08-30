CC      = gcc
CFLAGS  = -O2 -march=native -Wall -Wextra -std=c11
LDFLAGS = -lpthread -lm

WINCC      = x86_64-w64-mingw32-gcc
WINDRES    = x86_64-w64-mingw32-windres
WINLDFLAGS = -lpthread -lm -ladvapi32

# Gemeinsame Flags aller verteilbaren Binaries (Linux + Windows): voll
# statisch, gestrippt, eine einzige Datei ohne Laufzeitabhaengigkeit.
DISTFLAGS = -O2 -Wall -Wextra -std=c11 -static -s

# ISA-Level der verteilbaren Binaries. Bewusst NICHT -march=native: ein auf
# Zen 5 gebautes Binary wuerde per SIGILL auf schwaecheren CPUs sterben.
#   AVX2   = x86-64-v3 (AVX2/FMA/BMI, 256-bit-Stores) - jedes Zen, Intel ab
#            Haswell. Die Untergrenze, auf der ausgeliefert wird.
#   AVX512 = x86-64-v4 (AVX-512F/BW/DQ/VL, 512-bit-Stores) - nur Zen 4/Zen 5
#            und Intel mit AVX-512, SIGILL auf allem darunter (Zen 1-3,
#            5800X3D). Eigenes Artefakt neben dem AVX2-Build, kein Ersatz.
ISA_AVX2   = -march=x86-64-v3
ISA_AVX512 = -march=x86-64-v4

TARGET   = rampage
SRC      = rampage.c
RC       = assets/rampage.rc
ICO      = assets/rampage.ico
MANIFEST = assets/rampage.manifest
DESKTOP  = assets/rampage.desktop
LOGO     = assets/RAMpage512.png
RES      = rampage_res.o

# Version aus rampage.c (#define RAMPAGE_VERSION "0.8.12"). Die vier
# verteilbaren Binaries tragen Version, Plattform und ISA-Level im Namen,
# damit ein heruntergeladenes Release eindeutig bleibt.
VERSION      = $(shell sed -n 's/.*RAMPAGE_VERSION "\([0-9.]*\)".*/\1/p' $(SRC) | head -1)
LINUX_AVX2   = rampage_$(VERSION)_linux_avx2
LINUX_AVX512 = rampage_$(VERSION)_linux_avx512
WIN_AVX2     = rampage_$(VERSION)_windows_avx2.exe
WIN_AVX512   = rampage_$(VERSION)_windows_avx512.exe

# User-lokale Desktop-Integration (kein root). PREFIX ueberschreibbar.
PREFIX  ?= $(HOME)/.local
BINDIR  = $(PREFIX)/bin
APPDIR  = $(PREFIX)/share/applications
ICONDIR = $(PREFIX)/share/icons/hicolor/512x512/apps

.PHONY: all windows static static-avx512 dist install uninstall clean

all: $(TARGET)

# -march=native-Entwicklungsbuild, nicht verteilbar.
$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)
	@echo "Build OK: ./$(TARGET)"

# --- Verteilbare Linux-Binaries --------------------------------------------
static:        $(LINUX_AVX2)
static-avx512: $(LINUX_AVX512)

$(LINUX_AVX2): $(SRC)
	$(CC) $(DISTFLAGS) $(ISA_AVX2) -o $@ $< $(LDFLAGS)
	@echo "Static Linux AVX2 build OK: ./$@"

$(LINUX_AVX512): $(SRC)
	$(CC) $(DISTFLAGS) $(ISA_AVX512) -o $@ $< $(LDFLAGS)
	@echo "Static Linux AVX-512 build OK: ./$@"

# --- Verteilbare Windows-Binaries (Cross-Build inkl. Icon-Ressource) -------
windows: $(WIN_AVX2) $(WIN_AVX512)
	@rm -f $(RES)

$(RES): $(RC) $(ICO) $(MANIFEST)
	$(WINDRES) $(RC) -O coff -o $@

$(WIN_AVX2): $(SRC) $(RES)
	$(WINCC) $(DISTFLAGS) $(ISA_AVX2) -o $@ $(SRC) $(RES) $(WINLDFLAGS)
	@echo "Windows AVX2 build OK: ./$@"

$(WIN_AVX512): $(SRC) $(RES)
	$(WINCC) $(DISTFLAGS) $(ISA_AVX512) -o $@ $(SRC) $(RES) $(WINLDFLAGS)
	@echo "Windows AVX-512 build OK: ./$@"

# Alle vier verteilbaren Binaries auf einen Schlag.
dist: static static-avx512 windows

# Installiert das AVX2-Binary nach $(BINDIR)/rampage, das Logo als
# Themen-Icon und einen .desktop-Starter mit absolutem Exec-Pfad und
# Terminal=true - danach ist RAMpage im Anwendungsmenue und per Doppelklick
# startbar und oeffnet dabei ein Terminal. Rein user-lokal, kein root.
# "make uninstall" entfernt exakt diese drei Dateien wieder.
install: static
	install -Dm755 $(LINUX_AVX2) $(BINDIR)/rampage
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
	rm -f $(TARGET) $(LINUX_AVX2) $(LINUX_AVX512) $(WIN_AVX2) $(WIN_AVX512) $(RES)
