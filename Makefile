# OpenLink ColdFire - Makefile
# Open source GDB server for ColdFire/M68K debugging

CC = gcc
CFLAGS = -Wall -Wextra -O2 -I/usr/include/libusb-1.0
LDFLAGS = -lusb-1.0

PREFIX ?= /usr/local
BINDIR = $(PREFIX)/bin
UDEVDIR = /etc/udev/rules.d
SHAREDIR = $(PREFIX)/share/openlink-coldfire

# Source files
SRCDIR = src
SOURCES = $(SRCDIR)/m68k-gdbserver.c $(SRCDIR)/openlink_protocol.c $(SRCDIR)/elf_loader.c $(SRCDIR)/flash_gpl.c $(SRCDIR)/file_loader.c $(SRCDIR)/crc32.c
HEADERS = $(SRCDIR)/openlink_protocol.h $(SRCDIR)/elf_loader.h $(SRCDIR)/flash_gpl.h $(SRCDIR)/file_loader.h $(SRCDIR)/crc32.h $(SRCDIR)/flashloader_binary.h

# The flashloader runs on the target and needs the m68k-elf cross compiler.
# Its image is also kept in $(SRCDIR)/flashloader_binary.h (committed) and built
# into the server, so the server builds and programs flash without the toolchain.
CROSS_CC ?= m68k-elf-gcc
HAVE_CROSS_CC := $(shell command -v $(CROSS_CC) 2>/dev/null)

# Target binary
TARGET = m68k-gdbserver

# Host tests (file loader + CRC; no cross toolchain or hardware needed)
TESTDIR = tests
TEST_BIN = build/test_file_loader
TEST_SOURCES = $(TESTDIR)/test_file_loader.c $(SRCDIR)/file_loader.c $(SRCDIR)/crc32.c
TEST_HEADERS = $(SRCDIR)/file_loader.h $(SRCDIR)/crc32.h

.PHONY: all clean install uninstall install-udev install-templates flashloader test

all: flashloader $(TARGET)

# Build flashloader first (regenerates $(SRCDIR)/flashloader_binary.h), if the
# cross compiler is installed
flashloader:
ifneq ($(HAVE_CROSS_CC),)
	$(MAKE) -C flashloader
else
	@echo "$(CROSS_CC) not found: using the flashloader image in $(SRCDIR)/flashloader_binary.h"
endif

$(TARGET): $(SOURCES) $(HEADERS) flashloader
	$(CC) $(CFLAGS) -o $@ $(SOURCES) $(LDFLAGS)

# Host tests for the file loader and CRC (no cross toolchain or hardware needed)
test: $(TEST_BIN)
	./$(TEST_BIN)

$(TEST_BIN): $(TEST_SOURCES) $(TEST_HEADERS)
	@mkdir -p build
	$(CC) -Wall -Wextra -O2 -g -fsanitize=address,undefined -fno-sanitize-recover -I$(SRCDIR) -o $@ $(TEST_SOURCES)

clean:
	rm -f $(TARGET) $(TEST_BIN)
	$(MAKE) -C flashloader clean

install: $(TARGET) install-udev install-templates
	install -d $(DESTDIR)$(BINDIR)
	install -m 755 $(TARGET) $(DESTDIR)$(BINDIR)/
	@# The flashloader is built into the server; the ELF is installed only for use with -f
	@if [ -f flashloader/flashloader.elf ]; then \
		install -d $(DESTDIR)$(SHAREDIR)/flashloader; \
		install -m 644 flashloader/flashloader.elf $(DESTDIR)$(SHAREDIR)/flashloader/; \
		echo "  Flashloader ELF (for -f): $(DESTDIR)$(SHAREDIR)/flashloader/"; \
	fi
	@echo ""
	@echo "Installation complete!"
	@echo "  Binary: $(DESTDIR)$(BINDIR)/$(TARGET)"
	@echo "  Templates: $(DESTDIR)$(SHAREDIR)/templates/"
	@echo ""
	@echo "You may need to reconnect your USB device for udev rules to take effect."

install-udev:
	install -d $(DESTDIR)$(UDEVDIR)
	install -m 644 udev/58-openlink.rules $(DESTDIR)$(UDEVDIR)/
	@echo "Reloading udev rules..."
	-udevadm control --reload-rules 2>/dev/null || true
	-udevadm trigger 2>/dev/null || true
	@echo "NOTE: You may need to reconnect your USB device"

install-templates:
	install -d $(DESTDIR)$(SHAREDIR)/templates
	cp -r templates/eclipse $(DESTDIR)$(SHAREDIR)/templates/ 2>/dev/null || true
	cp -r templates/vscode $(DESTDIR)$(SHAREDIR)/templates/ 2>/dev/null || true

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/$(TARGET)
	rm -f $(DESTDIR)$(UDEVDIR)/58-openlink.rules
	rm -rf $(DESTDIR)$(SHAREDIR)
	-udevadm control --reload-rules 2>/dev/null || true

help:
	@echo "OpenLink ColdFire Build System"
	@echo ""
	@echo "Build Targets:"
	@echo "  all              - Build m68k-gdbserver"
	@echo "  flashloader      - Build flashloader only"
	@echo "  test             - Build and run host tests (file loader + CRC)"
	@echo "  clean            - Remove build artifacts"
	@echo ""
	@echo "Installation (requires root):"
	@echo "  sudo make install - Install with udev rules and templates"
	@echo "  install-udev      - Install udev rules only"
	@echo "  install-templates - Install IDE templates (Eclipse, VSCode)"
	@echo "  uninstall         - Remove installation"
	@echo ""
	@echo "Usage after installation:"
	@echo "  m68k-gdbserver --erase              # Erase flash"
	@echo "  m68k-gdbserver --program file.elf   # Program flash"
	@echo "  m68k-gdbserver --gdb                # Start GDB server"
	@echo ""
	@echo "Variables:"
	@echo "  PREFIX           - Installation prefix (default: /usr/local)"
	@echo "  DESTDIR          - Staging directory for packaging"
