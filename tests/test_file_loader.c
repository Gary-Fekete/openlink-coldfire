/*
 * Host-side tests for the file loader (src/file_loader.c) and the
 * CRC module (src/crc32.c).
 *
 * Build and run with:  make test
 *
 * The test binary is built with -fsanitize=address,undefined, so any
 * out-of-bounds access, undefined behaviour or memory leak in the
 * loader aborts the run. No cross toolchain or hardware is required.
 *
 * License: GPL v3
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>

#include "file_loader.h"
#include "crc32.h"

static int g_checks = 0;
static int g_failures = 0;

static void check(int cond, const char *what, int line) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("FAIL line %d: %s\n", line, what);
    }
}

#define CHECK(cond) check((cond), #cond, __LINE__)
#define CHECK_MSG(cond, msg) check((cond), (msg), __LINE__)

/* Test file paths (created at startup, removed at the end). The tests
 * prefer /tmp but fall back to the build directory when /tmp is not
 * writable. */
static char test_dir[64];
static char BIN_FILE[128];
static char ELF_FILE[128];
static char SREC_FILE[128];
static char HEX_FILE[128];
static char ODD_FILE[128];

static void init_test_files(void) {
    const char *dir = "build";
    FILE *probe = fopen("/tmp/openlink_probe", "w");
    if (probe) {
        fclose(probe);
        unlink("/tmp/openlink_probe");
        dir = "/tmp";
    }
    snprintf(test_dir, sizeof(test_dir), "%s", dir);
    snprintf(BIN_FILE, sizeof(BIN_FILE), "%s/openlink_test_fw.bin", dir);
    snprintf(ELF_FILE, sizeof(ELF_FILE), "%s/openlink_test_fw.elf", dir);
    snprintf(SREC_FILE, sizeof(SREC_FILE), "%s/openlink_test_fw.srec", dir);
    snprintf(HEX_FILE, sizeof(HEX_FILE), "%s/openlink_test_fw.hex", dir);
    snprintf(ODD_FILE, sizeof(ODD_FILE), "%s/openlink_test_fw.unknown", dir);
}

static int write_file(const char *path, const void *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) {
        /* Without a writable test directory there is nothing to test */
        perror(path);
        exit(2);
    }
    if (len > 0 && fwrite(data, 1, len, f) != len) {
        fclose(f);
        exit(2);
    }
    if (fclose(f) != 0) {
        exit(2);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Fixture builders                                                    */
/* ------------------------------------------------------------------ */

static void put_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

#define ELF_HDR_SIZE  52
#define ELF_PHDR_SIZE 32

/*
 * Build a minimal big-endian ELF32 executable with up to two PT_LOAD
 * segments (pass len1 == 0 for a single segment). Returns the file
 * size, or (size_t)-1 if buf is too small.
 */
static size_t build_elf(uint8_t *buf, size_t cap,
                        uint32_t addr0, const uint8_t *data0, size_t len0,
                        uint32_t addr1, const uint8_t *data1, size_t len1,
                        uint32_t entry) {
    int nseg = (len1 > 0) ? 2 : 1;
    size_t phoff = ELF_HDR_SIZE;
    size_t dataoff = phoff + (size_t)nseg * ELF_PHDR_SIZE;
    size_t total = dataoff + len0 + len1;
    if (cap < total) {
        return (size_t)-1;
    }

    memset(buf, 0, total);
    buf[0] = 0x7F;
    buf[1] = 'E';
    buf[2] = 'L';
    buf[3] = 'F';
    buf[4] = 1;   /* ELFCLASS32 */
    buf[5] = 2;   /* ELFDATA2MSB */
    buf[6] = 1;   /* e_version */
    put_be16(buf + 16, 2);              /* ET_EXEC */
    put_be16(buf + 18, 4);              /* EM_68K */
    put_be32(buf + 20, 1);              /* e_version */
    put_be32(buf + 24, entry);          /* e_entry */
    put_be32(buf + 28, phoff);          /* e_phoff */
    put_be16(buf + 40, ELF_HDR_SIZE);   /* e_ehsize */
    put_be16(buf + 42, ELF_PHDR_SIZE);  /* e_phentsize */
    put_be16(buf + 44, (uint16_t)nseg); /* e_phnum */

    uint32_t addrs[2] = { addr0, addr1 };
    const uint8_t *datas[2] = { data0, data1 };
    size_t lens[2] = { len0, len1 };
    size_t offs[2];
    offs[0] = dataoff;
    offs[1] = dataoff + len0;

    for (int i = 0; i < nseg; i++) {
        uint8_t *ph = buf + phoff + (size_t)i * ELF_PHDR_SIZE;
        put_be32(ph + 0, 1);            /* p_type = PT_LOAD */
        put_be32(ph + 4, (uint32_t)offs[i]);
        put_be32(ph + 8, addrs[i]);     /* p_vaddr */
        put_be32(ph + 12, addrs[i]);    /* p_paddr */
        put_be32(ph + 16, (uint32_t)lens[i]); /* p_filesz */
        put_be32(ph + 20, (uint32_t)lens[i]); /* p_memsz */
        put_be32(ph + 24, 5);           /* p_flags */
        put_be32(ph + 28, 4);           /* p_align */
        memcpy(buf + offs[i], datas[i], lens[i]);
    }
    return total;
}

static int srec_addr_bytes(int type) {
    if (type == 2 || type == 6 || type == 8) return 3;
    if (type == 3 || type == 7) return 4;
    return 2;
}

/*
 * Build a well-formed S-record line (terminated with LF).
 * data may be NULL when len == 0. Returns the line length, or 0 on
 * arguments that cannot form a valid record.
 */
static size_t build_srec(char *buf, size_t cap, int type, uint64_t addr,
                         const uint8_t *data, size_t len) {
    int ab = srec_addr_bytes(type);
    if (len > 250 || addr >> (8 * ab)) {
        return 0;  /* address does not fit in this record type */
    }
    size_t total = 4 + 2 * (size_t)(ab + 1 + len) + 1;
    if (cap < total) {
        return 0;
    }

    uint8_t bytes[260];
    int nb = 0;
    bytes[nb++] = (uint8_t)(ab + 1 + len);          /* count */
    for (int i = ab - 1; i >= 0; i--) {
        bytes[nb++] = (uint8_t)(addr >> (8 * i));
    }
    for (size_t i = 0; i < len; i++) {
        bytes[nb++] = data[i];
    }

    unsigned sum = 0;
    for (int i = 0; i < nb; i++) {
        sum += bytes[i];
    }
    bytes[nb++] = (uint8_t)((0xFF - sum) & 0xFF);   /* checksum */

    static const char hexd[] = "0123456789ABCDEF";
    size_t pos = 0;
    buf[pos++] = 'S';
    buf[pos++] = (char)('0' + type);
    for (int i = 0; i < nb; i++) {
        buf[pos++] = hexd[bytes[i] >> 4];
        buf[pos++] = hexd[bytes[i] & 0xF];
    }
    buf[pos++] = '\n';
    buf[pos] = '\0';
    return pos;
}

/* ------------------------------------------------------------------ */
/* Binary tests                                                        */
/* ------------------------------------------------------------------ */

static void test_bin(void) {
    uint8_t data[256];
    for (int i = 0; i < 256; i++) {
        data[i] = (uint8_t)(i ^ 0x5A);
    }
    CHECK(write_file(BIN_FILE, data, sizeof(data)) == 0);

    loaded_file_t f;
    CHECK(file_load(BIN_FILE, 0x2000, &f) == 0);
    CHECK(f.format == FILE_FORMAT_BIN);
    CHECK(f.num_segments == 1);
    CHECK(f.segments[0].addr == 0x2000);
    CHECK(f.segments[0].size == 256);
    CHECK(memcmp(f.segments[0].data, data, sizeof(data)) == 0);
    CHECK(f.entry_point == 0x2000);
    CHECK(f.total_size == 256);
    CHECK(f.min_addr == 0x2000);
    CHECK(f.max_addr == 0x2100);
    file_free(&f);

    /* An image that would extend past 0xFFFFFFFF must be rejected */
    CHECK(file_load(BIN_FILE, 0xFFFFFFFF, &f) == -1);
    CHECK(f.segments == NULL);
    CHECK(file_load(BIN_FILE, 0xFFFFFF00, &f) == -1);  /* ends at 0x100000000 */
    CHECK(f.segments == NULL);

    /* An empty file must be rejected */
    CHECK(write_file(BIN_FILE, data, 0) == 0);
    CHECK(file_load(BIN_FILE, 0, &f) == -1);
}

/* ------------------------------------------------------------------ */
/* ELF tests                                                           */
/* ------------------------------------------------------------------ */

/* Write buf as the ELF test file and load it; returns file_load()'s
 * result (the loaded file, if any, is freed). */
static int elf_loads(uint8_t *buf, size_t n) {
    if (write_file(ELF_FILE, buf, n) != 0) {
        return -100;
    }
    loaded_file_t f;
    int r = file_load(ELF_FILE, 0, &f);
    if (r == 0) {
        file_free(&f);
    }
    return r;
}

static void test_elf(void) {
    static uint8_t buf[8192];
    uint8_t d0[64], d1[32];
    for (int i = 0; i < 64; i++) d0[i] = (uint8_t)(0x10 + i);
    for (int i = 0; i < 32; i++) d1[i] = (uint8_t)(0x80 + i);

    size_t n = build_elf(buf, sizeof(buf), 0x1000, d0, sizeof(d0),
                         0x4000, d1, sizeof(d1), 0x1000);
    CHECK(n != (size_t)-1);
    CHECK(write_file(ELF_FILE, buf, n) == 0);

    loaded_file_t f;
    CHECK(file_load(ELF_FILE, 0, &f) == 0);
    CHECK(f.format == FILE_FORMAT_ELF);
    CHECK(f.num_segments == 2);
    CHECK(f.min_addr == 0x1000);
    CHECK(f.max_addr == 0x4020);
    CHECK(f.total_size == 96);
    CHECK(f.entry_point == 0x1000);
    CHECK(f.segments[0].addr == 0x1000);
    CHECK(f.segments[0].size == 64);
    CHECK(memcmp(f.segments[0].data, d0, sizeof(d0)) == 0);
    CHECK(f.segments[1].addr == 0x4000);
    CHECK(f.segments[1].size == 32);
    CHECK(memcmp(f.segments[1].data, d1, sizeof(d1)) == 0);
    file_free(&f);

    /* Truncated ELF header */
    CHECK(elf_loads(buf, 20) == -1);

    /* Bad magic */
    n = build_elf(buf, sizeof(buf), 0x1000, d0, sizeof(d0), 0, NULL, 0, 0x1000);
    buf[3] = 'X';
    CHECK(elf_loads(buf, n) == -1);

    /* Not a 32-bit ELF class */
    build_elf(buf, sizeof(buf), 0x1000, d0, sizeof(d0), 0, NULL, 0, 0x1000);
    buf[4] = 2;
    CHECK(elf_loads(buf, n) == -1);

    /* Not an executable */
    build_elf(buf, sizeof(buf), 0x1000, d0, sizeof(d0), 0, NULL, 0, 0x1000);
    put_be16(buf + 16, 1);  /* ET_REL */
    CHECK(elf_loads(buf, n) == -1);

    /* e_phentsize larger than the program header struct: the old code
     * read e_phentsize bytes into a 32-byte stack struct (overflow) */
    build_elf(buf, sizeof(buf), 0x1000, d0, sizeof(d0), 0, NULL, 0, 0x1000);
    put_be16(buf + 42, 64);
    CHECK(elf_loads(buf, n) == -1);

    /* e_phentsize smaller than the program header struct */
    build_elf(buf, sizeof(buf), 0x1000, d0, sizeof(d0), 0, NULL, 0, 0x1000);
    put_be16(buf + 42, 16);
    CHECK(elf_loads(buf, n) == -1);

    /* e_phentsize == 0 */
    build_elf(buf, sizeof(buf), 0x1000, d0, sizeof(d0), 0, NULL, 0, 0x1000);
    put_be16(buf + 42, 0);
    CHECK(elf_loads(buf, n) == -1);

    /* Program header table beyond the end of the file */
    build_elf(buf, sizeof(buf), 0x1000, d0, sizeof(d0), 0, NULL, 0, 0x1000);
    put_be32(buf + 28, 0x10000);
    CHECK(elf_loads(buf, n) == -1);

    /* e_phnum claims more headers than the file holds */
    build_elf(buf, sizeof(buf), 0x1000, d0, sizeof(d0), 0, NULL, 0, 0x1000);
    put_be16(buf + 44, 100);
    CHECK(elf_loads(buf, n) == -1);

    /* Segment data outside the file */
    build_elf(buf, sizeof(buf), 0x1000, d0, sizeof(d0), 0, NULL, 0, 0x1000);
    put_be32(buf + ELF_HDR_SIZE + 4, 0x9000);  /* p_offset */
    CHECK(elf_loads(buf, n) == -1);

    /* Segment file size beyond the end of the file */
    build_elf(buf, sizeof(buf), 0x1000, d0, sizeof(d0), 0, NULL, 0, 0x1000);
    put_be32(buf + ELF_HDR_SIZE + 16, 0x1000); /* p_filesz */
    CHECK(elf_loads(buf, n) == -1);

    /* Segment file size larger than FILE_MAX_SPAN */
    build_elf(buf, sizeof(buf), 0x1000, d0, sizeof(d0), 0, NULL, 0, 0x1000);
    put_be32(buf + ELF_HDR_SIZE + 16, FILE_MAX_SPAN + 1);
    CHECK(elf_loads(buf, n) == -1);

    /* Segment extending past 0xFFFFFFFF */
    build_elf(buf, sizeof(buf), 0x1000, d0, sizeof(d0), 0, NULL, 0, 0x1000);
    put_be32(buf + ELF_HDR_SIZE + 12, 0xFFFFFFF0); /* p_paddr */
    put_be32(buf + ELF_HDR_SIZE + 16, 0x20);       /* p_filesz */
    CHECK(elf_loads(buf, n) == -1);

    /* No loadable segments */
    build_elf(buf, sizeof(buf), 0x1000, d0, sizeof(d0), 0, NULL, 0, 0x1000);
    put_be32(buf + ELF_HDR_SIZE + 0, 4);  /* p_type = PT_NOTE */
    CHECK(elf_loads(buf, n) == -1);

    /* e_phnum == 0 */
    build_elf(buf, sizeof(buf), 0x1000, d0, sizeof(d0), 0, NULL, 0, 0x1000);
    put_be16(buf + 44, 0);
    CHECK(elf_loads(buf, n) == -1);
}

/* ------------------------------------------------------------------ */
/* S-Record tests                                                      */
/* ------------------------------------------------------------------ */

static void test_srec(void) {
    char line[2048];
    char file[8192];
    size_t pos, n;

    uint8_t d1[16], d2[16], d3[8];
    for (int i = 0; i < 16; i++) { d1[i] = (uint8_t)(0x01 + i); d2[i] = (uint8_t)(0x11 + i); }
    for (int i = 0; i < 8; i++) d3[i] = (uint8_t)(0x21 + i);

    loaded_file_t f;

    /* --- valid file: comments, blanks, S0/S1/S5/S9, CRLF, lowercase --- */
    pos = 0;
    n = (size_t)snprintf(file + pos, sizeof(file) - pos, "# comment\n"); pos += n;
    n = (size_t)snprintf(file + pos, sizeof(file) - pos, "\n");          pos += n;

    n = build_srec(line, sizeof(line), 0, 0x0000, (const uint8_t *)"TEST", 4);
    CHECK(n > 0); memcpy(file + pos, line, n); pos += n;

    n = build_srec(line, sizeof(line), 1, 0x2000, d1, sizeof(d1));
    CHECK(n > 0); memcpy(file + pos, line, n); pos += n;

    /* a data record with no data bytes is valid but carries nothing */
    n = build_srec(line, sizeof(line), 1, 0x2040, NULL, 0);
    CHECK(n > 0); memcpy(file + pos, line, n); pos += n;

    /* lowercase hex digits are fine */
    n = build_srec(line, sizeof(line), 1, 0x2080, d2, sizeof(d2));
    CHECK(n > 0);
    for (size_t i = 0; i < n; i++) {
        if (line[i] >= 'A' && line[i] <= 'F') {
            line[i] = (char)(line[i] - 'A' + 'a');
        }
    }
    memcpy(file + pos, line, n); pos += n;

    n = build_srec(line, sizeof(line), 5, 0x0002, NULL, 0);  /* record count */
    CHECK(n > 0); memcpy(file + pos, line, n); pos += n;

    n = build_srec(line, sizeof(line), 9, 0x2000, NULL, 0);  /* entry */
    CHECK(n > 0);
    memcpy(file + pos, line, n); pos += n;
    file[pos - 1] = '\r';  /* CRLF terminator */
    file[pos] = '\n'; pos++;
    file[pos] = '\0';

    CHECK(write_file(SREC_FILE, file, pos) == 0);
    CHECK(file_load(SREC_FILE, 0, &f) == 0);
    CHECK(f.format == FILE_FORMAT_SREC);
    CHECK(f.num_segments == 1);
    CHECK(f.min_addr == 0x2000);
    CHECK(f.max_addr == 0x2090);
    CHECK(f.total_size == 0x90);
    CHECK(f.segments[0].addr == 0x2000);
    CHECK(f.segments[0].size == 0x90);
    CHECK(f.entry_point == 0x2000);
    CHECK(memcmp(f.segments[0].data, d1, 16) == 0);
    CHECK(memcmp(f.segments[0].data + 0x80, d2, 16) == 0);
    for (int i = 16; i < 0x80; i++) {
        if (f.segments[0].data[i] != 0xFF) { CHECK_MSG(0, "gap not filled with 0xFF"); break; }
    }
    file_free(&f);

    /* --- S2 record (3-byte address), no entry record --- */
    pos = 0;
    n = build_srec(line, sizeof(line), 2, 0x00ABCD, d1, 4);
    CHECK(n > 0); memcpy(file + pos, line, n); pos += n;
    CHECK(write_file(SREC_FILE, file, pos) == 0);
    CHECK(file_load(SREC_FILE, 0, &f) == 0);
    CHECK(f.min_addr == 0x00ABCD);
    CHECK(f.max_addr == 0x00ABD1);
    CHECK(f.entry_point == 0x00ABCD);  /* falls back to lowest address */
    file_free(&f);

    /* --- S3 record (4-byte address) --- */
    pos = 0;
    n = build_srec(line, sizeof(line), 3, 0x10000000, d3, sizeof(d3));
    CHECK(n > 0); memcpy(file + pos, line, n); pos += n;
    CHECK(write_file(SREC_FILE, file, pos) == 0);
    CHECK(file_load(SREC_FILE, 0, &f) == 0);
    CHECK(f.min_addr == 0x10000000);
    CHECK(f.max_addr == 0x10000008);
    CHECK(f.entry_point == 0x10000000);
    file_free(&f);

    /* --- entry point record types S7/S8, first entry record wins --- */
    pos = 0;
    n = build_srec(line, sizeof(line), 1, 0x2000, d1, 4);
    CHECK(n > 0); memcpy(file + pos, line, n); pos += n;
    n = build_srec(line, sizeof(line), 9, 0x2000, NULL, 0);
    CHECK(n > 0); memcpy(file + pos, line, n); pos += n;
    n = build_srec(line, sizeof(line), 7, 0x00002080, NULL, 0);
    CHECK(n > 0); memcpy(file + pos, line, n); pos += n;
    CHECK(write_file(SREC_FILE, file, pos) == 0);
    CHECK(file_load(SREC_FILE, 0, &f) == 0);
    CHECK(f.entry_point == 0x2000);  /* first entry record wins */
    file_free(&f);

    pos = 0;
    n = build_srec(line, sizeof(line), 1, 0x2000, d1, 4);
    CHECK(n > 0); memcpy(file + pos, line, n); pos += n;
    n = build_srec(line, sizeof(line), 8, 0x002080, NULL, 0);
    CHECK(n > 0); memcpy(file + pos, line, n); pos += n;
    CHECK(write_file(SREC_FILE, file, pos) == 0);
    CHECK(file_load(SREC_FILE, 0, &f) == 0);
    CHECK(f.entry_point == 0x2080);
    file_free(&f);

    /* An S9 record with address 0 leaves the entry at the lowest
     * address (historical behaviour: 0 means "no entry given"). */
    pos = 0;
    n = build_srec(line, sizeof(line), 1, 0x2000, d1, 4);
    CHECK(n > 0); memcpy(file + pos, line, n); pos += n;
    n = build_srec(line, sizeof(line), 9, 0x0000, NULL, 0);
    CHECK(n > 0); memcpy(file + pos, line, n); pos += n;
    CHECK(write_file(SREC_FILE, file, pos) == 0);
    CHECK(file_load(SREC_FILE, 0, &f) == 0);
    CHECK(f.entry_point == 0x2000);
    file_free(&f);

    /* --- malformed lines --- */

    /* bad checksum */
    pos = 0;
    n = build_srec(line, sizeof(line), 1, 0x2000, d1, sizeof(d1));
    CHECK(n > 0);
    line[n - 2] = (line[n - 2] == '0') ? '1' : '0';  /* break checksum */
    memcpy(file + pos, line, n); pos += n;
    CHECK(write_file(SREC_FILE, file, pos) == 0);
    CHECK(file_load(SREC_FILE, 0, &f) == -1);

    /* bad record type (S4 does not exist) */
    pos = 0;
    n = build_srec(line, sizeof(line), 1, 0x2000, d1, 4);
    CHECK(n > 0); memcpy(file + pos, line, n); pos += n;
    file[1] = '4';  /* overwrite the type digit */
    CHECK(write_file(SREC_FILE, file, pos) == 0);
    CHECK(file_load(SREC_FILE, 0, &f) == -1);

    /* non-digit type character */
    strcpy(file, "SZ062000F0F0F0F0\n");
    CHECK(file_load(SREC_FILE, 0, &f) == -1);

    /* a lone 'S' */
    strcpy(file, "S\n");
    CHECK(file_load(SREC_FILE, 0, &f) == -1);

    /* 'S' with too few characters */
    strcpy(file, "S0\n");
    CHECK(file_load(SREC_FILE, 0, &f) == -1);

    /* count byte does not match the line */
    pos = 0;
    n = build_srec(line, sizeof(line), 1, 0x2000, d1, sizeof(d1));
    CHECK(n > 0);
    line[2] = (line[2] == '0') ? '1' : '0';  /* break count byte */
    memcpy(file + pos, line, n); pos += n;
    CHECK(write_file(SREC_FILE, file, pos) == 0);
    CHECK(file_load(SREC_FILE, 0, &f) == -1);

    /* truncated record (odd number of digits) */
    pos = 0;
    n = build_srec(line, sizeof(line), 1, 0x2000, d1, sizeof(d1));
    CHECK(n > 0);
    memcpy(file + pos, line, n - 2); pos += n - 2;  /* drop checksum digit */
    file[pos++] = '\n';
    CHECK(write_file(SREC_FILE, file, pos) == 0);
    CHECK(file_load(SREC_FILE, 0, &f) == -1);

    /* non-hex character in the data */
    pos = 0;
    n = build_srec(line, sizeof(line), 1, 0x2000, d1, sizeof(d1));
    CHECK(n > 0);
    line[8] = 'Z';
    memcpy(file + pos, line, n); pos += n;
    CHECK(write_file(SREC_FILE, file, pos) == 0);
    CHECK(file_load(SREC_FILE, 0, &f) == -1);

    /* line too long for the line buffer */
    pos = 0;
    file[pos++] = 'S';
    file[pos++] = '1';
    for (int i = 0; i < 3000; i++) file[pos++] = '0';
    file[pos++] = '\n';
    CHECK(write_file(SREC_FILE, file, pos) == 0);
    CHECK(file_load(SREC_FILE, 0, &f) == -1);

    /* --- address range limits --- */

    /* data extending past 0xFFFFFFFF */
    pos = 0;
    n = build_srec(line, sizeof(line), 3, 0xFFFFFFF8, d1, 16);
    CHECK(n > 0); memcpy(file + pos, line, n); pos += n;
    CHECK(write_file(SREC_FILE, file, pos) == 0);
    CHECK(file_load(SREC_FILE, 0, &f) == -1);

    /* span larger than FILE_MAX_SPAN (S3 records carry 4-byte addresses) */
    pos = 0;
    n = build_srec(line, sizeof(line), 3, 0x00000000, d1, 4);
    CHECK(n > 0); memcpy(file + pos, line, n); pos += n;
    n = build_srec(line, sizeof(line), 3, 0x01000001, d2, 4);
    CHECK(n > 0); memcpy(file + pos, line, n); pos += n;
    CHECK(write_file(SREC_FILE, file, pos) == 0);
    CHECK(file_load(SREC_FILE, 0, &f) == -1);

    /* span of exactly FILE_MAX_SPAN is allowed */
    pos = 0;
    n = build_srec(line, sizeof(line), 3, 0x00000000, d1, 4);
    CHECK(n > 0); memcpy(file + pos, line, n); pos += n;
    n = build_srec(line, sizeof(line), 3, 0x00FFFFFC, d2, 4);
    CHECK(n > 0); memcpy(file + pos, line, n); pos += n;
    CHECK(write_file(SREC_FILE, file, pos) == 0);
    CHECK(file_load(SREC_FILE, 0, &f) == 0);
    CHECK(f.min_addr == 0x00000000);
    CHECK(f.max_addr == 0x01000000);
    CHECK(f.total_size == FILE_MAX_SPAN);
    CHECK(memcmp(f.segments[0].data, d1, 4) == 0);
    CHECK(memcmp(f.segments[0].data + FILE_MAX_SPAN - 4, d2, 4) == 0);
    file_free(&f);

    /* --- no data at all --- */
    pos = 0;
    n = build_srec(line, sizeof(line), 0, 0x0000, (const uint8_t *)"TEST", 4);
    CHECK(n > 0); memcpy(file + pos, line, n); pos += n;
    n = build_srec(line, sizeof(line), 9, 0x2000, NULL, 0);
    CHECK(n > 0); memcpy(file + pos, line, n); pos += n;
    CHECK(write_file(SREC_FILE, file, pos) == 0);
    CHECK(file_load(SREC_FILE, 0, &f) == -1);

    /* file with only blank/comment lines */
    strcpy(file, "\n# nothing here\n");
    CHECK(file_load(SREC_FILE, 0, &f) == -1);
}

/* ------------------------------------------------------------------ */
/* file_get_contiguous tests                                           */
/* ------------------------------------------------------------------ */

static void test_get_contiguous(void) {
    uint8_t *data;
    uint32_t base, size;

    /* NULL file */
    CHECK(file_get_contiguous(NULL, &base, &data, &size) == -1);

    /* no segments */
    loaded_file_t f;
    memset(&f, 0, sizeof(f));
    CHECK(file_get_contiguous(&f, &base, &data, &size) == -1);

    /* segments pointer NULL with num_segments > 0 */
    f.num_segments = 1;
    CHECK(file_get_contiguous(&f, &base, &data, &size) == -1);

    uint8_t s0[16], s1[16];
    for (int i = 0; i < 16; i++) { s0[i] = (uint8_t)i; s1[i] = (uint8_t)(0x40 + i); }
    load_segment_t segs[2];
    segs[0].addr = 0x2000; segs[0].data = s0; segs[0].size = 16;
    segs[1].addr = 0x2080; segs[1].data = s1; segs[1].size = 16;

    /* max_addr <= min_addr */
    f.segments = segs;
    f.num_segments = 1;
    f.min_addr = 0x2000;
    f.max_addr = 0x2000;
    CHECK(file_get_contiguous(&f, &base, &data, &size) == -1);
    f.max_addr = 0x1000;
    CHECK(file_get_contiguous(&f, &base, &data, &size) == -1);

    /* segment below min_addr */
    f.num_segments = 1;
    f.min_addr = 0x2000;
    f.max_addr = 0x2090;
    segs[0].addr = 0x1FF0;
    CHECK(file_get_contiguous(&f, &base, &data, &size) == -1);

    /* segment past max_addr */
    segs[0].addr = 0x2000;
    segs[0].size = 0x100;  /* ends at 0x2100 > 0x2090 */
    CHECK(file_get_contiguous(&f, &base, &data, &size) == -1);
    segs[0].size = 16;

    /* segment with data == NULL and size > 0 */
    segs[0].data = NULL;
    CHECK(file_get_contiguous(&f, &base, &data, &size) == -1);
    segs[0].data = s0;

    /* span larger than FILE_MAX_SPAN */
    f.min_addr = 0x00000000;
    f.max_addr = FILE_MAX_SPAN + 1;
    CHECK(file_get_contiguous(&f, &base, &data, &size) == -1);

    /* valid merge with a 0xFF-filled gap */
    f.min_addr = 0x2000;
    f.max_addr = 0x2090;
    f.num_segments = 2;
    CHECK(file_get_contiguous(&f, &base, &data, &size) == 0);
    CHECK(base == 0x2000);
    CHECK(size == 0x90);
    CHECK(memcmp(data, s0, 16) == 0);
    CHECK(memcmp(data + 0x80, s1, 16) == 0);
    for (int i = 16; i < 0x80; i++) {
        if (data[i] != 0xFF) { CHECK_MSG(0, "gap not filled with 0xFF"); break; }
    }
    free(data);

    /* span of exactly FILE_MAX_SPAN is allowed */
    f.min_addr = 0x00000000;
    f.max_addr = FILE_MAX_SPAN;
    f.num_segments = 1;
    segs[0].addr = 0x10;
    segs[0].size = 16;
    CHECK(file_get_contiguous(&f, &base, &data, &size) == 0);
    CHECK(size == FILE_MAX_SPAN);
    CHECK(base == 0x00000000);
    free(data);
}

/* ------------------------------------------------------------------ */
/* Format detection tests                                              */
/* ------------------------------------------------------------------ */

static void test_detect(void) {
    CHECK(file_detect_format("firmware.bin") == FILE_FORMAT_BIN);
    CHECK(file_detect_format("firmware.BIN") == FILE_FORMAT_BIN);
    CHECK(file_detect_format("firmware.elf") == FILE_FORMAT_ELF);
    CHECK(file_detect_format("firmware.s19") == FILE_FORMAT_SREC);
    CHECK(file_detect_format("firmware.srec") == FILE_FORMAT_SREC);
    CHECK(file_detect_format("firmware.s") == FILE_FORMAT_SREC);
    CHECK(file_detect_format("firmware.mot") == FILE_FORMAT_SREC);
    CHECK(file_detect_format("no_such_file_anywhere") == FILE_FORMAT_UNKNOWN);

    /* content detection for unknown extensions */
    /* a leading ':' is not treated as a known format */
    static const uint8_t colon_line[] = ":00000001FF\n";
    CHECK(write_file(ODD_FILE, colon_line, sizeof(colon_line) - 1) == 0);
    CHECK(file_detect_format(ODD_FILE) == FILE_FORMAT_UNKNOWN);

    static const uint8_t elf_magic[] = { 0x7F, 'E', 'L', 'F', 1, 2, 1, 0 };
    CHECK(write_file(ODD_FILE, elf_magic, sizeof(elf_magic)) == 0);
    CHECK(file_detect_format(ODD_FILE) == FILE_FORMAT_ELF);

    CHECK(write_file(ODD_FILE, "S0060000F0F0F0F0\n", 15) == 0);
    CHECK(file_detect_format(ODD_FILE) == FILE_FORMAT_SREC);

    /* unknown content stays unknown */
    static const uint8_t junk[] = { 0x00, 0x01, 0x02, 0x03, 0x04 };
    CHECK(write_file(ODD_FILE, junk, sizeof(junk)) == 0);
    CHECK(file_detect_format(ODD_FILE) == FILE_FORMAT_UNKNOWN);

    /* file_load falls back to binary for unknown formats */
    uint8_t fw[32];
    for (int i = 0; i < 32; i++) fw[i] = (uint8_t)i;
    CHECK(write_file(ODD_FILE, fw, sizeof(fw)) == 0);
    loaded_file_t f;
    CHECK(file_load(ODD_FILE, 0x400, &f) == 0);
    CHECK(f.format == FILE_FORMAT_BIN);
    CHECK(f.segments[0].addr == 0x400);
    CHECK(memcmp(f.segments[0].data, fw, sizeof(fw)) == 0);
    file_free(&f);

    /* Intel HEX is not supported: a .hex or .ihex file is refused by
     * name and never reaches the binary fallback */
    static const char hex_text[] = ":0400000000010203F6\n:00000001FF\n";
    CHECK(write_file(HEX_FILE, hex_text, sizeof(hex_text) - 1) == 0);
    CHECK(file_load(HEX_FILE, 0, &f) == -1);
    CHECK(f.segments == NULL && f.num_segments == 0);
    char hex2[128];
    snprintf(hex2, sizeof(hex2), "%s/openlink_test_fw.IHEX", test_dir);
    CHECK(write_file(hex2, hex_text, sizeof(hex_text) - 1) == 0);
    CHECK(file_load(hex2, 0, &f) == -1);
    unlink(hex2);
    /* a binary file under the same name is refused too */
    CHECK(write_file(HEX_FILE, fw, sizeof(fw)) == 0);
    CHECK(file_load(HEX_FILE, 0x400, &f) == -1);
}

/* ------------------------------------------------------------------ */
/* CRC tests                                                           */
/* ------------------------------------------------------------------ */

/* Bit-by-bit reference for the documented algorithm: polynomial
 * 0x04c11db7, MSB-first, no final XOR. */
static uint32_t crc32_reference(const uint8_t *buf, uint32_t len, uint32_t init) {
    uint32_t crc = init;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= (uint32_t)buf[i] << 24;
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x80000000u) ? ((crc << 1) ^ 0x04C11DB7u) : (crc << 1);
        }
    }
    return crc;
}

static void test_crc32(void) {
    static const uint8_t s[] = "123456789";

    /* Known vectors (GDB qCRC semantics) */
    CHECK(xcrc32(s, 9, 0xFFFFFFFF) == 0x0376E6E7u);
    CHECK(xcrc32(s, 9, 0) == 0x89A1897Fu);
    CHECK(xcrc32(s, 0, 0x12345678) == 0x12345678);  /* len 0 returns init */

    /* The table-driven implementation must match the bit-by-bit
     * reference for arbitrary data and initial values. */
    uint8_t buf[512];
    srand(1234);
    for (int iter = 0; iter < 64; iter++) {
        size_t len = (size_t)(rand() % (sizeof(buf) + 1));
        for (size_t i = 0; i < len; i++) {
            buf[i] = (uint8_t)rand();
        }
        uint32_t init = (uint32_t)rand() ^ ((uint32_t)rand() << 15);
        CHECK(xcrc32(buf, (uint32_t)len, init) == crc32_reference(buf, (uint32_t)len, init));
    }

    memset(buf, 0x00, sizeof(buf));
    CHECK(xcrc32(buf, sizeof(buf), 0xFFFFFFFF) == crc32_reference(buf, sizeof(buf), 0xFFFFFFFF));
    memset(buf, 0xFF, sizeof(buf));
    CHECK(xcrc32(buf, sizeof(buf), 0) == crc32_reference(buf, sizeof(buf), 0));
}

/* ------------------------------------------------------------------ */
/* Fuzz tests: randomly corrupted files must never crash or leak       */
/* ------------------------------------------------------------------ */

static void fuzz_format(const char *path, const uint8_t *valid, size_t valid_len,
                        int iterations, unsigned seed) {
    uint8_t *buf = malloc(valid_len + 64);
    if (!buf) {
        CHECK_MSG(0, "fuzz: out of memory");
        return;
    }

    /* Silence the loader's error messages during the loop */
    int saved_err = dup(STDERR_FILENO);
    int null_fd = open("/dev/null", O_WRONLY);
    if (saved_err < 0 || null_fd < 0) {
        CHECK_MSG(0, "fuzz: cannot redirect stderr");
        free(buf);
        return;
    }
    dup2(null_fd, STDERR_FILENO);

    srand(seed);
    int ok_count = 0;
    for (int i = 0; i < iterations; i++) {
        memcpy(buf, valid, valid_len);
        size_t len = valid_len;

        int muts = 1 + rand() % 6;
        for (int m = 0; m < muts; m++) {
            int kind = rand() % 4;
            if (kind == 0 && len > 0) {
                /* flip a byte */
                size_t p = (size_t)rand() % len;
                buf[p] = (uint8_t)rand();
            } else if (kind == 1) {
                /* truncate */
                len = (size_t)rand() % (len + 1);
            } else if (kind == 2) {
                /* append random bytes */
                size_t add = (size_t)rand() % 16;
                for (size_t j = 0; j < add && len < valid_len + 64; j++) {
                    buf[len++] = (uint8_t)rand();
                }
            } else if (len > 0) {
                /* insert a newline or CR */
                size_t p = (size_t)rand() % len;
                buf[p] = (rand() & 1) ? '\n' : '\r';
            }
        }

        if (write_file(path, buf, len) != 0) {
            CHECK_MSG(0, "fuzz: write failed");
            break;
        }

        loaded_file_t f;
        if (file_load(path, 0x2000, &f) == 0) {
            ok_count++;
            uint8_t *data;
            uint32_t base, size;
            if (file_get_contiguous(&f, &base, &data, &size) == 0) {
                free(data);
            }
            file_free(&f);
        }
    }

    dup2(saved_err, STDERR_FILENO);
    close(saved_err);
    close(null_fd);
    free(buf);

    printf("  fuzz %-12s: %d/%d corrupted files loaded cleanly\n",
           path, ok_count, iterations);
}

static void test_fuzz(void) {
    const int ITERS = 750;

    uint8_t bin[128];
    for (int i = 0; i < (int)sizeof(bin); i++) bin[i] = (uint8_t)(i * 7 + 3);
    CHECK(write_file(BIN_FILE, bin, sizeof(bin)) == 0);
    loaded_file_t probe;
    CHECK(file_load(BIN_FILE, 0, &probe) == 0);  /* fixture must be valid */
    file_free(&probe);
    fuzz_format(BIN_FILE, bin, sizeof(bin), ITERS, 1);

    static uint8_t elfbuf[8192];
    uint8_t d0[48];
    for (int i = 0; i < (int)sizeof(d0); i++) d0[i] = (uint8_t)(i ^ 0x33);
    size_t n = build_elf(elfbuf, sizeof(elfbuf), 0x2000, d0, sizeof(d0),
                         0, NULL, 0, 0x2000);
    CHECK(n != (size_t)-1);
    CHECK(write_file(ELF_FILE, elfbuf, n) == 0);
    fuzz_format(ELF_FILE, elfbuf, n, ITERS, 2);

    char srec[1024];
    size_t pos = 0;
    char line[512];
    size_t ln = build_srec(line, sizeof(line), 0, 0, (const uint8_t *)"FI", 2);
    CHECK(ln > 0); memcpy(srec + pos, line, ln); pos += ln;
    ln = build_srec(line, sizeof(line), 1, 0x2000, d0, sizeof(d0));
    CHECK(ln > 0); memcpy(srec + pos, line, ln); pos += ln;
    ln = build_srec(line, sizeof(line), 3, 0x1000, d0, 8);
    CHECK(ln > 0); memcpy(srec + pos, line, ln); pos += ln;
    ln = build_srec(line, sizeof(line), 9, 0x2000, NULL, 0);
    CHECK(ln > 0); memcpy(srec + pos, line, ln); pos += ln;
    CHECK(write_file(SREC_FILE, srec, pos) == 0);
    fuzz_format(SREC_FILE, (const uint8_t *)srec, pos, ITERS, 3);

    /* unknown extension: exercises the binary fall-back path */
    fuzz_format(ODD_FILE, bin, sizeof(bin), ITERS / 2, 5);
}

/* ------------------------------------------------------------------ */

int main(void) {
    /* Line-buffer stdout so FAIL messages survive a sanitizer abort */
    setvbuf(stdout, NULL, _IOLBF, 0);

    init_test_files();
    printf("OpenLink ColdFire: file loader and CRC tests\n");

    test_bin();
    test_elf();
    test_srec();
    test_get_contiguous();
    test_detect();
    test_crc32();
    test_fuzz();

    unlink(BIN_FILE);
    unlink(ELF_FILE);
    unlink(SREC_FILE);
    unlink(HEX_FILE);
    unlink(ODD_FILE);

    printf("\n%d checks, %d failures\n", g_checks, g_failures);
    if (g_failures != 0) {
        printf("TESTS FAILED\n");
        return 1;
    }
    printf("All tests passed\n");
    return 0;
}