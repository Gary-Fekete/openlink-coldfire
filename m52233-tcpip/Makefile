# TCP/IP stack for the M52233DEMO (MCF52233 ColdFire)
#
#   make test     build and run the host tests (no hardware, no cross compiler)
#   make interop  run the stack against Linux's own networking on a TAP device,
#                 in a private network namespace (no root needed)
#   make interop-dhcp  the DHCP client against dnsmasq, the same way
#   make interop-mqtt  the MQTT client against a broker, the same way
#   make interop-tls   HTTPS against OpenSSL, curl and Python, the same way
#   make test-crypto   the cryptography against OpenSSL (needs the openssl program)
#   make firmware build the firmware for the board (needs m68k-elf-gcc)
#   make flash    program it with OpenLink ColdFire's m68k-gdbserver

HOST_CC ?= gcc
HOST_CFLAGS = -std=c11 -Wall -Wextra -Wpedantic -Wshadow -g -O1 -Istack
SANITIZE = -fsanitize=address,undefined -fno-sanitize-recover=undefined

STACK_SRC = stack/net_core.c stack/arp.c stack/ipv4.c stack/udp.c stack/tcp.c stack/dhcp.c \
            stack/dns.c stack/http.c stack/mqtt.c stack/tls.c stack/crypto.c
STACK_HDR = stack/net.h stack/net_config.h stack/tls.h stack/crypto.h

BUILD = build

.PHONY: all test test-crypto test-wycheproof fuzz-tls interop interop-dhcp interop-mqtt interop-tls firmware flash bench flash-bench tls-identity clean

# ---- Firmware for the M52233DEMO ----
CROSS = m68k-elf-
FW_CC = $(CROSS)gcc
FW_CPU = -mcpu=52235 -msoft-float
# Three TCP connections: the stack's state has to fit in 32 KB of RAM
# together with the Ethernet buffers. A web request may be 1024 bytes: a
# browser's headers alone come to about 750 (the stack's default of 512 is
# enough for curl and scripts, and was found too small for browsers).
FW_CFLAGS = $(FW_CPU) -std=gnu11 -Os -g -Wall -Wextra -Wshadow \
            -ffunction-sections -fdata-sections -ffreestanding -fstack-usage \
            -Istack -Iport/m52233 -DNET_TCP_SOCKETS=3 -DNET_TCP_IDLE_TIMEOUT_MS=60000u \
            -DNET_HTTP_REQ_MAX=1024
# No C library and no libgcc: for -mcpu=52235 the toolchain would link their
# plain 68000 builds, which contain instructions ColdFire does not have
FW_LDFLAGS = $(FW_CPU) -nostdlib -nostartfiles -T port/m52233/m52233.ld \
             -Wl,--gc-sections -Wl,-Map=$(BUILD)/firmware.map
FW_SRC = port/m52233/main.c port/m52233/board.c port/m52233/fec.c \
         port/m52233/adc_noise.c port/m52233/libc_min.c $(STACK_SRC)
FW_HDR = port/m52233/board.h port/m52233/fec.h port/m52233/adc_noise.h $(STACK_HDR)
GDBSERVER ?= m68k-gdbserver

# The public-key cryptography's inner routines are in assembly for this
# chip: multiplication with its EMAC unit (port/m52233/emac_mul.S), addition
# and subtraction with its carry flag (port/m52233/bn_addsub.S).
# ASM=0  builds the C versions instead.
ASM ?= 1
ifeq ($(strip $(ASM)),1)
FW_ASM_FLAGS = -DCRYPTO_ASM=1
FW_ASM_SRC = port/m52233/emac_mul.S port/m52233/bn_addsub.S
else
FW_ASM_FLAGS = -DCRYPTO_ASM=0
FW_ASM_SRC =
endif

# The web server's password is given at build time and is not in the
# sources:  make firmware WEB_PASSWORD=...  (letters, digits and - _ . only),
# or put  WEB_PASSWORD = ...  in a file local.mk next to this Makefile, which
# git ignores. Without one the web server has no password.
-include local.mk
WEB_USER ?= admin
ifneq ($(strip $(WEB_PASSWORD)),)
ifneq ($(shell printf '%s' '$(WEB_PASSWORD)' | tr -d 'A-Za-z0-9_.-'),)
$(error WEB_PASSWORD may contain only letters, digits and - _ .)
endif
FW_CFLAGS += -DWEB_USER='"$(WEB_USER)"' -DWEB_PASSWORD='"$(WEB_PASSWORD)"' -DNET_HTTP_REALM='"M52233DEMO"'
FW_PASSWORD_NOTE = web server: password protected (user $(WEB_USER))
else
FW_PASSWORD_NOTE = web server: NO PASSWORD (build with WEB_PASSWORD=... to set one)
endif

# MQTT is left out of the firmware unless a broker is named:
#   make firmware MQTT_BROKER=192.168.1.10   (an address or a name; in local.mk
#   if it is to stay). Optional: MQTT_ID=... (client id and topic prefix,
#   default m52233demo), MQTT_USER=... MQTT_PASSWORD=...
ifneq ($(strip $(MQTT_BROKER)),)
ifneq ($(shell printf '%s' '$(MQTT_BROKER)$(MQTT_ID)$(MQTT_USER)$(MQTT_PASSWORD)' | tr -d 'A-Za-z0-9_.-'),)
$(error MQTT_BROKER, MQTT_ID, MQTT_USER and MQTT_PASSWORD may contain only letters, digits and - _ .)
endif
FW_CFLAGS += -DMQTT_BROKER='"$(MQTT_BROKER)"'
ifneq ($(strip $(MQTT_ID)),)
FW_CFLAGS += -DMQTT_ID='"$(MQTT_ID)"'
endif
ifneq ($(strip $(MQTT_PASSWORD)),)
FW_CFLAGS += -DMQTT_USER='"$(MQTT_USER)"' -DMQTT_PASSWORD='"$(MQTT_PASSWORD)"'
endif
FW_MQTT_NOTE = MQTT: connects to the broker at $(MQTT_BROKER)
else
FW_CFLAGS += -DNET_WITH_MQTT=0
FW_MQTT_NOTE = MQTT: not built in (the firmware opens no connections)
endif

# HTTPS instead of HTTP:  make firmware TLS=1  (in local.mk if it is to stay),
# after  make tls-identity  has made the board's key and certificate. The
# web server then needs one request slot only (TLS serves one connection at
# a time), which pays for a request buffer large enough for what browsers
# send; and the stack gets more room, for the cryptography.
ifeq ($(strip $(TLS)),1)
ifeq ($(wildcard port/m52233/tls_identity.h),)
$(error TLS=1 needs port/m52233/tls_identity.h: run  make tls-identity  first)
endif
FW_CFLAGS += -DNET_WITH_TLS=1 -DNET_HTTP_CONNS=1 -DNET_TLS_TX_MAX=640 $(FW_ASM_FLAGS)
FW_SRC += $(FW_ASM_SRC)
FW_LDFLAGS += -Wl,--defsym=STACK_SIZE=0xC00
FW_TLS_NOTE = web server: HTTPS on port 443 (the stack's own TLS 1.3; ASM=$(strip $(ASM)))
FW_TLS_DEP = port/m52233/tls_identity.h
else
FW_CFLAGS += -DNET_WITH_TLS=0
FW_TLS_NOTE = web server: plain HTTP on port 80 (build with TLS=1 for HTTPS)
FW_TLS_DEP =
endif

# The board's TLS key and certificate (ADDR and NAME are what the
# certificate is for; defaults: the fallback address, and "coldfire")
tls-identity:
	tools/make_tls_identity.sh $(ADDR) $(NAME)

all: test

test: $(BUILD)/test_net $(BUILD)/test_tcp $(BUILD)/test_tcp_idle $(BUILD)/test_dhcp $(BUILD)/test_dns \
      $(BUILD)/test_http $(BUILD)/test_mqtt $(BUILD)/test_bignum $(BUILD)/test_pid
	./$(BUILD)/test_net
	./$(BUILD)/test_tcp
	./$(BUILD)/test_tcp_idle
	./$(BUILD)/test_dhcp
	./$(BUILD)/test_dns
	./$(BUILD)/test_http
	./$(BUILD)/test_mqtt
	./$(BUILD)/test_bignum
	./$(BUILD)/test_pid

# The PID controller of the guide, against a simulated water tank
$(BUILD)/test_pid: tests/test_pid.c port/m52233/pid.c port/m52233/pid.h
	@mkdir -p $(BUILD)
	$(HOST_CC) $(HOST_CFLAGS) $(SANITIZE) -Iport/m52233 -o $@ tests/test_pid.c port/m52233/pid.c -lm

$(BUILD)/test_bignum: tests/test_bignum.c port/m52233/asm_check.c port/m52233/asm_check.h stack/crypto.c stack/crypto.h
	@mkdir -p $(BUILD)
	$(HOST_CC) $(HOST_CFLAGS) $(SANITIZE) -Iport/m52233 -o $@ tests/test_bignum.c port/m52233/asm_check.c stack/crypto.c

$(BUILD)/test_mqtt: tests/test_mqtt.c tests/test_util.h $(STACK_SRC) $(STACK_HDR)
	@mkdir -p $(BUILD)
	$(HOST_CC) $(HOST_CFLAGS) $(SANITIZE) -o $@ tests/test_mqtt.c $(STACK_SRC)

# Two request slots, fewer than there are sockets, so that the test can
# fill them and see a further client turned away
$(BUILD)/test_http: tests/test_http.c tests/test_util.h $(STACK_SRC) $(STACK_HDR)
	@mkdir -p $(BUILD)
	$(HOST_CC) $(HOST_CFLAGS) $(SANITIZE) -DNET_HTTP_CONNS=2 -o $@ tests/test_http.c $(STACK_SRC)

$(BUILD)/test_dns: tests/test_dns.c tests/test_util.h $(STACK_SRC) $(STACK_HDR)
	@mkdir -p $(BUILD)
	$(HOST_CC) $(HOST_CFLAGS) $(SANITIZE) -o $@ tests/test_dns.c $(STACK_SRC)

$(BUILD)/test_dhcp: tests/test_dhcp.c tests/test_util.h $(STACK_SRC) $(STACK_HDR)
	@mkdir -p $(BUILD)
	$(HOST_CC) $(HOST_CFLAGS) $(SANITIZE) -o $@ tests/test_dhcp.c $(STACK_SRC)

# The same TCP tests file built with the idle timeout on runs only that test
$(BUILD)/test_tcp_idle: tests/test_tcp.c tests/test_util.h $(STACK_SRC) $(STACK_HDR)
	@mkdir -p $(BUILD)
	$(HOST_CC) $(HOST_CFLAGS) $(SANITIZE) -DNET_TCP_IDLE_TIMEOUT_MS=60000u -o $@ tests/test_tcp.c $(STACK_SRC)

$(BUILD)/test_tcp: tests/test_tcp.c tests/test_util.h $(STACK_SRC) $(STACK_HDR)
	@mkdir -p $(BUILD)
	$(HOST_CC) $(HOST_CFLAGS) $(SANITIZE) -o $@ tests/test_tcp.c $(STACK_SRC)

$(BUILD)/test_net: tests/test_net.c tests/test_util.h $(STACK_SRC) $(STACK_HDR)
	@mkdir -p $(BUILD)
	$(HOST_CC) $(HOST_CFLAGS) $(SANITIZE) -o $@ tests/test_net.c $(STACK_SRC)

interop: $(BUILD)/tap_stack
	unshare -Urn tests/interop.sh

# The cryptography against OpenSSL and Python (needs the openssl program)
CRYPTO_SRC = stack/crypto.c
test-crypto: $(BUILD)/crypto_tool
	python3 -I -B tests/test_crypto.py $(BUILD)/crypto_tool

# Coverage-guided fuzzing of the TLS server (tests/fuzz_tls.c) with clang's
# libFuzzer and the sanitizers. Inputs that make it fail are kept in
# build/fuzz/crashes; what the fuzzer has learnt is kept in build/fuzz/corpus
# and reused by the next run. Each process writes a log, build/fuzz/fuzz-N.log.
# (libFuzzer's -fork mode is not used: with clang 23.1 it crashes in the
# fuzzer's own code after a few seconds.)
#   make fuzz-tls                     five minutes on every processor
#   make fuzz-tls FUZZ_SECONDS=3600 FUZZ_JOBS=8
FUZZ_CC ?= clang
FUZZ_SECONDS ?= 300
FUZZ_JOBS ?= $(shell nproc)

$(BUILD)/fuzz_tls: tests/fuzz_tls.c tests/fuzz_tls_hello.h tests/test_util.h $(STACK_SRC) $(STACK_HDR)
	@mkdir -p $(BUILD)
	$(FUZZ_CC) -std=c11 -g -O1 -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=undefined \
		-Istack -Itests -Wall -Wextra -Wno-unused-function -Wno-unused-variable \
		-o $@ tests/fuzz_tls.c $(filter-out stack/tls.c,$(STACK_SRC))

fuzz-tls: $(BUILD)/fuzz_tls
	@mkdir -p $(BUILD)/fuzz/corpus $(BUILD)/fuzz/seeds $(BUILD)/fuzz/crashes
	python3 -I -B tests/fuzz_tls_seeds.py $(BUILD)/fuzz/seeds
	cd $(BUILD)/fuzz && ../fuzz_tls -jobs=$(FUZZ_JOBS) -workers=$(FUZZ_JOBS) -max_total_time=$(FUZZ_SECONDS) \
		-max_len=3000 -artifact_prefix=crashes/ corpus seeds > /dev/null 2>&1; \
		for f in fuzz-*.log; do tail -n 2 $$f | head -n 1; done | sort | tail -n 3
	@echo "failing inputs kept in $(BUILD)/fuzz/crashes: $$(ls $(BUILD)/fuzz/crashes | wc -l)"

# The Project Wycheproof test vectors for the algorithms the stack has
# (X25519, ChaCha20-Poly1305, HMAC-SHA-256, HKDF-SHA-256). The files are
# not part of this repository: they are fetched from the project's own
# when they are not in build/wycheproof yet.
WYCHEPROOF_URL = https://raw.githubusercontent.com/C2SP/wycheproof/main/testvectors_v1
WYCHEPROOF_FILES = x25519_test.json chacha20_poly1305_test.json hmac_sha256_test.json hkdf_sha256_test.json

test-wycheproof: $(BUILD)/crypto_tool
	@mkdir -p $(BUILD)/wycheproof
	@for f in $(WYCHEPROOF_FILES); do \
		[ -s $(BUILD)/wycheproof/$$f ] || { echo "fetching $$f"; \
		curl -sfL -m 120 -o $(BUILD)/wycheproof/$$f $(WYCHEPROOF_URL)/$$f || exit 1; }; \
	done
	python3 -I -B tests/test_wycheproof.py $(BUILD)/crypto_tool $(BUILD)/wycheproof

$(BUILD)/crypto_tool: tests/crypto_tool.c $(CRYPTO_SRC) stack/crypto.h
	@mkdir -p $(BUILD)
	$(HOST_CC) $(HOST_CFLAGS) $(SANITIZE) -o $@ tests/crypto_tool.c $(CRYPTO_SRC)

# The MQTT client against a test broker (and mosquitto, if installed); about a minute
interop-mqtt: $(BUILD)/tap_stack
	unshare -Urn python3 -I -B tests/interop_mqtt.py

# HTTPS (the stack's own TLS 1.3) against OpenSSL, curl and Python; about half a minute
interop-tls: $(BUILD)/tap_stack
	unshare -Urn python3 -I -B tests/interop_tls.py

# The DHCP client against dnsmasq; takes about 80 seconds
interop-dhcp: $(BUILD)/tap_stack
	unshare -Urn tests/interop_dhcp.sh

$(BUILD)/tap_stack: host/tap_main.c $(STACK_SRC) $(STACK_HDR)
	@mkdir -p $(BUILD)
	$(HOST_CC) $(HOST_CFLAGS) $(SANITIZE) -o $@ host/tap_main.c $(STACK_SRC)

firmware: $(BUILD)/firmware.elf

# FORCE: the password and broker come from the command line, which make
# cannot see changing, so the firmware is built afresh every time
$(BUILD)/firmware.elf: $(FW_SRC) $(FW_HDR) port/m52233/startup.S port/m52233/m52233.ld $(wildcard local.mk) $(FW_TLS_DEP) FORCE
	@mkdir -p $(BUILD)
	@$(FW_CC) $(FW_CFLAGS) -fno-builtin -fno-tree-loop-distribute-patterns \
		$(FW_LDFLAGS) -o $@ port/m52233/startup.S $(FW_SRC)
	@echo "$(FW_TLS_NOTE)"
	@echo "$(FW_PASSWORD_NOTE)"
	@echo "$(FW_MQTT_NOTE)"
	$(CROSS)objcopy -O srec $@ $(BUILD)/firmware.s19
	$(CROSS)size $@

flash: $(BUILD)/firmware.elf
	$(GDBSERVER) --program $(BUILD)/firmware.elf -v

# A firmware without network that times the cryptography on the board and
# checks its answers; the results are read with a debugger (see the source)
bench: $(BUILD)/bench.elf

$(BUILD)/bench.elf: port/m52233/bench_crypto.c port/m52233/bench_expect.h port/m52233/board.c port/m52233/board.h \
		port/m52233/libc_min.c port/m52233/startup.S port/m52233/m52233.ld stack/crypto.c stack/crypto.h \
		port/m52233/emac_mul.S port/m52233/bn_addsub.S port/m52233/asm_check.c port/m52233/asm_check.h \
		port/m52233/adc_noise.c port/m52233/adc_noise.h FORCE
	@mkdir -p $(BUILD)
	$(FW_CC) $(FW_CPU) -std=gnu11 -Os -g -Wall -Wextra -Wshadow -ffunction-sections -fdata-sections \
		-ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns -Istack -Iport/m52233 $(FW_ASM_FLAGS) \
		$(FW_CPU) -nostdlib -nostartfiles -T port/m52233/m52233.ld -Wl,--gc-sections \
		-o $@ port/m52233/startup.S port/m52233/bench_crypto.c port/m52233/board.c port/m52233/libc_min.c stack/crypto.c \
		port/m52233/asm_check.c port/m52233/adc_noise.c $(FW_ASM_SRC)
	$(CROSS)size $@

flash-bench: $(BUILD)/bench.elf
	$(GDBSERVER) --program $(BUILD)/bench.elf -v

FORCE:

clean:
	rm -rf $(BUILD)
