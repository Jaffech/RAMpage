CC      = gcc
CFLAGS  = -O2 -march=native -Wall -Wextra -std=c11
LDFLAGS = -lpthread -lm

WINCC      = x86_64-w64-mingw32-gcc
WINDRES    = x86_64-w64-mingw32-windres
WINCFLAGS  = -O2 -Wall -Wextra -std=c11 -static
WINLDFLAGS = -lpthread -lm -ladvapi32

TARGET     = rampage
WIN_TARGET = rampage.exe
SRC        = rampage.c
RC         = assets/rampage.rc
ICO        = assets/rampage.ico
MANIFEST   = assets/rampage.manifest
RES        = rampage_res.o

.PHONY: all windows clean install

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

clean:
	rm -f $(TARGET) $(WIN_TARGET) $(RES)

install: $(TARGET)
	install -m 755 $(TARGET) /usr/local/bin/
	@echo "Installed to /usr/local/bin/$(TARGET)"
