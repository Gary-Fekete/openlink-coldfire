/*
 * File Loader for OpenLink ColdFire
 *
 * Supports loading firmware files in various formats:
 * - .bin  - Raw binary (loaded at base address)
 * - .elf  - ELF executable (uses embedded load addresses)
 * - .s19, .srec - Motorola S-Record
 *
 * The loader is hardened against malformed input: records and ELF
 * headers are fully validated before any memory is allocated or
 * written, address arithmetic that can leave the 32-bit address space
 * is done in 64 bits and rejected, and every error path releases
 * everything it allocated.
 *
 * License: GPL v3
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include "file_loader.h"

/* ELF header structures (32-bit big-endian) */
#define ELF_MAGIC       0x7F454C46  /* "\x7FELF" */
#define ELFCLASS32      1           /* 32-bit ELF object */
#define ET_EXEC         2           /* Executable file */
#define EM_68K          4           /* Motorola 68K */
#define PT_LOAD         1           /* Loadable segment */

typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint32_t e_entry;
    uint32_t e_phoff;
    uint32_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} __attribute__((packed)) Elf32_Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_offset;
    uint32_t p_vaddr;
    uint32_t p_paddr;
    uint32_t p_filesz;
    uint32_t p_memsz;
    uint32_t p_flags;
    uint32_t p_align;
} __attribute__((packed)) Elf32_Phdr;

/* Line buffer size for S-Record lines */
#define LINE_BUF_SIZE 1024

/* Big-endian conversion helpers */
static uint16_t be16(uint16_t val) {
    return ((val & 0xFF) << 8) | ((val >> 8) & 0xFF);
}

static uint32_t be32(uint32_t val) {
    return ((val & 0xFF) << 24) |
           ((val & 0xFF00) << 8) |
           ((val >> 8) & 0xFF00) |
           ((val >> 24) & 0xFF);
}

/* Get file extension (lowercase) */
static const char *get_extension(const char *filename) {
    const char *dot = strrchr(filename, '.');
    return dot ? dot + 1 : "";
}

/*
 * Read one line from a text file into buf.
 *
 * A trailing LF or CRLF is stripped from the line.
 *
 * @return  0  - a line was read (NUL-terminated in buf)
 *          1  - end of file, nothing read
 *         -1  - the line is longer than bufsize - 1 characters
 */
static int read_line(FILE *f, char *buf, size_t bufsize) {
    if (!fgets(buf, (int)bufsize, f)) {
        return 1;
    }

    size_t len = strlen(buf);
    if (len > 0 && buf[len - 1] == '\n') {
        buf[--len] = '\0';
        if (len > 0 && buf[len - 1] == '\r') {
            buf[--len] = '\0';
        }
        return 0;
    }

    /* The buffer filled up without a newline: the line either ends
     * right here (end of file without newline, or a line of exactly
     * bufsize - 1 characters) or it continues past the buffer. */
    int c = fgetc(f);
    if (c == EOF || c == '\n') {
        return 0;
    }
    return -1;
}

file_format_t file_detect_format(const char *filename) {
    const char *ext = get_extension(filename);

    if (strcasecmp(ext, "bin") == 0) {
        return FILE_FORMAT_BIN;
    } else if (strcasecmp(ext, "elf") == 0) {
        return FILE_FORMAT_ELF;
    } else if (strcasecmp(ext, "s19") == 0 ||
               strcasecmp(ext, "srec") == 0 ||
               strcasecmp(ext, "s") == 0 ||
               strcasecmp(ext, "mot") == 0) {
        return FILE_FORMAT_SREC;
    }

    /* Try to detect by file content */
    FILE *f = fopen(filename, "rb");
    if (!f) {
        return FILE_FORMAT_UNKNOWN;
    }

    uint8_t magic[4];
    size_t nread = fread(magic, 1, sizeof(magic), f);
    fclose(f);

    if (nread >= 4) {
        /* Check ELF magic */
        if (magic[0] == 0x7F && magic[1] == 'E' &&
            magic[2] == 'L' && magic[3] == 'F') {
            return FILE_FORMAT_ELF;
        }
        /* Check S-Record (starts with 'S') */
        if (magic[0] == 'S' && isdigit(magic[1])) {
            return FILE_FORMAT_SREC;
        }
    }
    return FILE_FORMAT_UNKNOWN;
}

int file_load_bin(const char *filename, uint32_t base_addr, loaded_file_t *file_out) {
    FILE *f = fopen(filename, "rb");
    if (!f) {
        fprintf(stderr, "Error: Cannot open file '%s'\n", filename);
        return -1;
    }

    /* Get file size */
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    if (size <= 0 || size > 0x100000) {  /* Max 1MB */
        fprintf(stderr, "Error: Invalid file size %ld\n", size);
        fclose(f);
        return -1;
    }

    /* The image must fit in the 32-bit address space */
    uint64_t end = (uint64_t)base_addr + (uint64_t)size;
    if (end > 0xFFFFFFFFull) {
        fprintf(stderr, "Error: Image at 0x%08X extends past 0xFFFFFFFF\n", base_addr);
        fclose(f);
        return -1;
    }

    /* Allocate segment */
    file_out->segments = malloc(sizeof(load_segment_t));
    if (!file_out->segments) {
        fprintf(stderr, "Error: Out of memory\n");
        fclose(f);
        return -1;
    }

    file_out->segments[0].data = malloc(size);
    if (!file_out->segments[0].data) {
        fprintf(stderr, "Error: Out of memory\n");
        free(file_out->segments);
        fclose(f);
        return -1;
    }

    /* Read file */
    if (fread(file_out->segments[0].data, 1, size, f) != (size_t)size) {
        fprintf(stderr, "Error: Failed to read file\n");
        free(file_out->segments[0].data);
        free(file_out->segments);
        fclose(f);
        return -1;
    }

    fclose(f);

    /* Fill in file info */
    file_out->format = FILE_FORMAT_BIN;
    file_out->num_segments = 1;
    file_out->segments[0].addr = base_addr;
    file_out->segments[0].size = size;
    file_out->entry_point = base_addr;
    file_out->total_size = size;
    file_out->min_addr = base_addr;
    file_out->max_addr = (uint32_t)end;

    return 0;
}

int file_load_elf(const char *filename, loaded_file_t *file_out) {
    FILE *f = fopen(filename, "rb");
    if (!f) {
        fprintf(stderr, "Error: Cannot open file '%s'\n", filename);
        return -1;
    }

    /* Get file size (used to validate that headers point inside the file) */
    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsize < 0) {
        fprintf(stderr, "Error: Cannot determine file size\n");
        fclose(f);
        return -1;
    }
    uint64_t file_size = (uint64_t)fsize;

    /* Read ELF header */
    Elf32_Ehdr ehdr;
    if (fread(&ehdr, 1, sizeof(ehdr), f) != sizeof(ehdr)) {
        fprintf(stderr, "Error: Failed to read ELF header\n");
        fclose(f);
        return -1;
    }

    /* Verify ELF magic */
    if (ehdr.e_ident[0] != 0x7F || ehdr.e_ident[1] != 'E' ||
        ehdr.e_ident[2] != 'L' || ehdr.e_ident[3] != 'F') {
        fprintf(stderr, "Error: Invalid ELF magic\n");
        fclose(f);
        return -1;
    }

    /* Verify ELF class (these structures describe 32-bit objects) */
    if (ehdr.e_ident[4] != ELFCLASS32) {
        fprintf(stderr, "Error: Not a 32-bit ELF file\n");
        fclose(f);
        return -1;
    }

    /* Check big-endian (M68K) */
    int is_be = (ehdr.e_ident[5] == 2);

    /* Convert header fields */
    uint16_t e_type = is_be ? be16(ehdr.e_type) : ehdr.e_type;
    uint16_t e_machine = is_be ? be16(ehdr.e_machine) : ehdr.e_machine;
    uint32_t e_entry = is_be ? be32(ehdr.e_entry) : ehdr.e_entry;
    uint32_t e_phoff = is_be ? be32(ehdr.e_phoff) : ehdr.e_phoff;
    uint16_t e_ehsize = is_be ? be16(ehdr.e_ehsize) : ehdr.e_ehsize;
    uint16_t e_phentsize = is_be ? be16(ehdr.e_phentsize) : ehdr.e_phentsize;
    uint16_t e_phnum = is_be ? be16(ehdr.e_phnum) : ehdr.e_phnum;

    /* Verify executable and M68K */
    if (e_type != ET_EXEC) {
        fprintf(stderr, "Error: Not an executable ELF (type=%d)\n", e_type);
        fclose(f);
        return -1;
    }

    if (e_machine != EM_68K) {
        fprintf(stderr, "Warning: Not M68K architecture (machine=%d)\n", e_machine);
    }

    /* The header must be consistent with the structures read from it */
    if (e_ehsize != (uint16_t)sizeof(Elf32_Ehdr) ||
        e_phentsize != (uint16_t)sizeof(Elf32_Phdr)) {
        fprintf(stderr, "Error: Inconsistent ELF header\n");
        fclose(f);
        return -1;
    }

    /* The program header table must lie entirely within the file */
    if ((uint64_t)e_phoff > file_size ||
        (uint64_t)e_phnum * e_phentsize > file_size - (uint64_t)e_phoff) {
        fprintf(stderr, "Error: Program header table outside file\n");
        fclose(f);
        return -1;
    }

    /* First pass: validate loadable segments and count them */
    int num_load = 0;
    fseek(f, e_phoff, SEEK_SET);
    for (int i = 0; i < e_phnum; i++) {
        Elf32_Phdr phdr;
        if (fread(&phdr, 1, e_phentsize, f) != e_phentsize) {
            /* Cannot happen: the table was validated above */
            fprintf(stderr, "Error: Failed to read program header\n");
            fclose(f);
            return -1;
        }
        uint32_t p_type = is_be ? be32(phdr.p_type) : phdr.p_type;
        uint32_t p_offset = is_be ? be32(phdr.p_offset) : phdr.p_offset;
        uint32_t p_paddr = is_be ? be32(phdr.p_paddr) : phdr.p_paddr;
        uint32_t p_filesz = is_be ? be32(phdr.p_filesz) : phdr.p_filesz;

        if (p_type != PT_LOAD || p_filesz == 0) {
            continue;
        }
        if (p_filesz > FILE_MAX_SPAN) {
            fprintf(stderr, "Error: Segment file size exceeds maximum span\n");
            fclose(f);
            return -1;
        }
        if ((uint64_t)p_paddr + p_filesz > 0xFFFFFFFFull) {
            fprintf(stderr, "Error: Segment extends past 0xFFFFFFFF\n");
            fclose(f);
            return -1;
        }
        if ((uint64_t)p_offset + p_filesz > file_size) {
            fprintf(stderr, "Error: Segment data outside file\n");
            fclose(f);
            return -1;
        }
        num_load++;
    }

    if (num_load == 0) {
        fprintf(stderr, "Error: No loadable segments\n");
        fclose(f);
        return -1;
    }

    /* Allocate segments */
    file_out->segments = calloc(num_load, sizeof(load_segment_t));
    if (!file_out->segments) {
        fprintf(stderr, "Error: Out of memory\n");
        fclose(f);
        return -1;
    }

    /* Load segments */
    file_out->format = FILE_FORMAT_ELF;
    file_out->num_segments = 0;
    file_out->entry_point = e_entry;
    file_out->total_size = 0;
    file_out->min_addr = 0xFFFFFFFF;
    file_out->max_addr = 0;

    fseek(f, e_phoff, SEEK_SET);
    for (int i = 0; i < e_phnum; i++) {
        Elf32_Phdr phdr;
        if (fread(&phdr, 1, e_phentsize, f) != e_phentsize) {
            /* Cannot happen: the table was validated above */
            fprintf(stderr, "Error: Failed to read program header\n");
            file_free(file_out);
            fclose(f);
            return -1;
        }

        uint32_t p_type = is_be ? be32(phdr.p_type) : phdr.p_type;
        uint32_t p_offset = is_be ? be32(phdr.p_offset) : phdr.p_offset;
        uint32_t p_paddr = is_be ? be32(phdr.p_paddr) : phdr.p_paddr;
        uint32_t p_filesz = is_be ? be32(phdr.p_filesz) : phdr.p_filesz;

        if (p_type != PT_LOAD || p_filesz == 0) {
            continue;
        }

        load_segment_t *seg = &file_out->segments[file_out->num_segments];
        seg->addr = p_paddr;
        seg->size = p_filesz;
        seg->data = malloc(p_filesz);
        if (!seg->data) {
            fprintf(stderr, "Error: Out of memory\n");
            file_free(file_out);
            fclose(f);
            return -1;
        }

        /* Read segment data - save position to continue reading program headers */
        long phdr_pos = ftell(f);
        fseek(f, p_offset, SEEK_SET);
        if (fread(seg->data, 1, p_filesz, f) != p_filesz) {
            fprintf(stderr, "Error: Failed to read segment\n");
            file_free(file_out);
            fclose(f);
            return -1;
        }
        fseek(f, phdr_pos, SEEK_SET);

        file_out->num_segments++;

        if (p_filesz > UINT32_MAX - file_out->total_size) {
            fprintf(stderr, "Error: Total size overflow\n");
            file_free(file_out);
            fclose(f);
            return -1;
        }
        file_out->total_size += p_filesz;

        if (p_paddr < file_out->min_addr) {
            file_out->min_addr = p_paddr;
        }
        uint32_t end = (uint32_t)((uint64_t)p_paddr + p_filesz);
        if (end > file_out->max_addr) {
            file_out->max_addr = end;
        }
    }

    fclose(f);
    return 0;
}

/* Parse hex character */
static int hex_char(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

/* Parse hex byte from two characters; -1 if either character is not hex */
static int hex_byte(const char *s) {
    int hi = hex_char(s[0]);
    if (hi < 0) return -1;
    int lo = hex_char(s[1]);
    if (lo < 0) return -1;
    return (hi << 4) | lo;
}

/* Number of address bytes in an S-record of the given type */
static int srec_addr_bytes(int type) {
    switch (type) {
        case 2: case 6: case 8:  return 3;
        case 3: case 7:          return 4;
        default:                 return 2;  /* S0, S1, S5, S9 */
    }
}

/* Parsed S-record */
typedef struct {
    int type;             /* Record type digit (0-9, excluding 4) */
    uint32_t addr;        /* Address field */
    uint8_t data[256];    /* Decoded data bytes */
    int data_len;         /* Number of data bytes */
} srec_record_t;

/*
 * Validate and parse one S-record line (line terminator already stripped).
 *
 * A well-formed record is: 'S', a type digit 0-3 or 5-9, then an even
 * number of hex digits (upper or lower case); a count byte equal to the
 * number of bytes that follow it; at least the count, address and
 * checksum bytes for its type (2 address bytes for S0/S1/S5/S9, 3 for
 * S2/S6/S8, 4 for S3/S7); and a correct checksum (the low 8 bits of the
 * sum of all bytes from the count to the checksum are 0xFF).
 *
 * @return  0  - the line is a well-formed record
 *         -1  - the line is not a well-formed record
 */
static int srec_parse_line(const char *line, srec_record_t *rec) {
    size_t len = strlen(line);

    if (len < 6 || line[0] != 'S') {
        return -1;
    }

    char t = line[1];
    if (t < '0' || t > '9' || t == '4') {
        return -1;
    }
    int type = t - '0';
    int addr_bytes = srec_addr_bytes(type);

    int byte_count = hex_byte(&line[2]);
    if (byte_count < 0) {
        return -1;
    }

    /* The count byte must equal the number of bytes that follow it:
     * the record is exactly 2 + 2 * byte_count characters long. */
    if (len != (size_t)4 + 2 * (size_t)byte_count) {
        return -1;
    }

    /* At least the address bytes and the checksum byte for this type */
    if (byte_count < addr_bytes + 1) {
        return -1;
    }

    /* Every remaining character must be a hex digit, and the checksum
     * (sum of all bytes from the count to the checksum) must be 0xFF
     * modulo 256. */
    unsigned sum = (unsigned)byte_count;
    for (int i = 0; i < byte_count; i++) {
        int b = hex_byte(&line[4 + i * 2]);
        if (b < 0) {
            return -1;
        }
        sum += (unsigned)b;
    }
    if ((sum & 0xFF) != 0xFF) {
        return -1;
    }

    uint32_t addr = 0;
    for (int i = 0; i < addr_bytes; i++) {
        addr = (addr << 8) | (uint32_t)hex_byte(&line[4 + i * 2]);
    }

    rec->type = type;
    rec->addr = addr;
    rec->data_len = byte_count - addr_bytes - 1;
    for (int i = 0; i < rec->data_len; i++) {
        rec->data[i] = (uint8_t)hex_byte(&line[4 + (addr_bytes + i) * 2]);
    }
    return 0;
}

int file_load_srec(const char *filename, loaded_file_t *file_out) {
    FILE *f = fopen(filename, "r");
    if (!f) {
        fprintf(stderr, "Error: Cannot open file '%s'\n", filename);
        return -1;
    }

    /* First pass: validate every record, find address range and entry point */
    char line[LINE_BUF_SIZE];
    int num_records = 0;
    uint32_t min_addr = 0xFFFFFFFF;
    uint32_t max_addr = 0;
    uint32_t entry_point = 0;
    int have_entry = 0;
    int rc;

    while ((rc = read_line(f, line, sizeof(line))) == 0) {
        if (line[0] != 'S') {
            continue;  /* blank lines, comments: ignored */
        }

        srec_record_t rec;
        if (srec_parse_line(line, &rec) != 0) {
            fprintf(stderr, "Error: Malformed S-Record line\n");
            fclose(f);
            return -1;
        }

        if (rec.type >= 1 && rec.type <= 3 && rec.data_len > 0) {
            /* S1, S2, S3 data records */
            uint64_t end = (uint64_t)rec.addr + rec.data_len;
            if (end > 0xFFFFFFFFull) {
                fprintf(stderr, "Error: Record extends past 0xFFFFFFFF\n");
                fclose(f);
                return -1;
            }
            num_records++;
            if (rec.addr < min_addr) {
                min_addr = rec.addr;
            }
            uint32_t end32 = (uint32_t)end;
            if (end32 > max_addr) {
                max_addr = end32;
            }
        } else if (rec.type >= 7 && rec.type <= 9 && !have_entry) {
            /* S7, S8, S9 entry point records: first one wins */
            entry_point = rec.addr;
            have_entry = 1;
        }
        /* S0, S5, S6 records: validated, otherwise ignored */
    }

    if (rc == -1) {
        fprintf(stderr, "Error: S-Record line too long\n");
        fclose(f);
        return -1;
    }

    if (num_records == 0) {
        fprintf(stderr, "Error: No data records in S-Record file\n");
        fclose(f);
        return -1;
    }

    uint32_t span = max_addr - min_addr;
    if (span > FILE_MAX_SPAN) {
        fprintf(stderr, "Error: Address span exceeds maximum\n");
        fclose(f);
        return -1;
    }

    /* Allocate one contiguous segment */
    file_out->segments = malloc(sizeof(load_segment_t));
    if (!file_out->segments) {
        fprintf(stderr, "Error: Out of memory\n");
        fclose(f);
        return -1;
    }

    file_out->segments[0].data = malloc(span);
    if (!file_out->segments[0].data) {
        fprintf(stderr, "Error: Out of memory\n");
        free(file_out->segments);
        fclose(f);
        return -1;
    }

    /* Initialize with 0xFF (erased flash value) */
    memset(file_out->segments[0].data, 0xFF, span);

    /* Second pass: load data */
    fseek(f, 0, SEEK_SET);
    while ((rc = read_line(f, line, sizeof(line))) == 0) {
        if (line[0] != 'S') {
            continue;
        }

        srec_record_t rec;
        if (srec_parse_line(line, &rec) != 0) {
            /* Cannot happen: every line was validated in the first pass */
            fprintf(stderr, "Error: Malformed S-Record line\n");
            file_free(file_out);
            fclose(f);
            return -1;
        }

        if (rec.type >= 1 && rec.type <= 3 && rec.data_len > 0) {
            for (int i = 0; i < rec.data_len; i++) {
                file_out->segments[0].data[rec.addr - min_addr + i] = rec.data[i];
            }
        }
    }

    if (rc == -1) {
        fprintf(stderr, "Error: S-Record line too long\n");
        file_free(file_out);
        fclose(f);
        return -1;
    }

    fclose(f);

    /* Fill in file info */
    file_out->format = FILE_FORMAT_SREC;
    file_out->num_segments = 1;
    file_out->segments[0].addr = min_addr;
    file_out->segments[0].size = span;
    file_out->entry_point = entry_point ? entry_point : min_addr;
    file_out->total_size = span;
    file_out->min_addr = min_addr;
    file_out->max_addr = max_addr;

    return 0;
}

int file_load(const char *filename, uint32_t base_addr, loaded_file_t *file_out) {
    memset(file_out, 0, sizeof(*file_out));

    /* Intel HEX is not supported. Refuse it by name instead of letting it
     * reach the binary fallback, which would load the text of the file. */
    const char *ext = get_extension(filename);
    if (strcasecmp(ext, "hex") == 0 || strcasecmp(ext, "ihex") == 0) {
        fprintf(stderr, "Error: Intel HEX files are not supported "
                        "(use ELF, S-Record or binary)\n");
        return -1;
    }

    file_format_t format = file_detect_format(filename);

    switch (format) {
        case FILE_FORMAT_BIN:
            return file_load_bin(filename, base_addr, file_out);

        case FILE_FORMAT_ELF:
            return file_load_elf(filename, file_out);

        case FILE_FORMAT_SREC:
            return file_load_srec(filename, file_out);

        default:
            /* Try binary as fallback */
            fprintf(stderr, "Warning: Unknown format, assuming binary\n");
            return file_load_bin(filename, base_addr, file_out);
    }
}

void file_free(loaded_file_t *file) {
    if (!file) return;

    if (file->segments) {
        for (int i = 0; i < file->num_segments; i++) {
            if (file->segments[i].data) {
                free(file->segments[i].data);
            }
        }
        free(file->segments);
    }

    memset(file, 0, sizeof(*file));
}

void file_print_info(const loaded_file_t *file) {
    const char *format_name;
    switch (file->format) {
        case FILE_FORMAT_BIN:  format_name = "Binary"; break;
        case FILE_FORMAT_ELF:  format_name = "ELF"; break;
        case FILE_FORMAT_SREC: format_name = "S-Record"; break;
        default:               format_name = "Unknown"; break;
    }

    printf("File Format:   %s\n", format_name);
    printf("Segments:      %d\n", file->num_segments);
    printf("Total Size:    %u bytes (0x%X)\n", file->total_size, file->total_size);
    printf("Address Range: 0x%08X - 0x%08X\n", file->min_addr, file->max_addr);
    printf("Entry Point:   0x%08X\n", file->entry_point);

    for (int i = 0; i < file->num_segments; i++) {
        printf("  Segment %d:   0x%08X - 0x%08X (%u bytes)\n",
               i, file->segments[i].addr,
               file->segments[i].addr + file->segments[i].size,
               file->segments[i].size);
    }
}

int file_get_contiguous(const loaded_file_t *file, uint32_t *base_addr,
                        uint8_t **data_out, uint32_t *size_out) {
    if (!file || file->num_segments <= 0 || !file->segments) {
        return -1;
    }

    if (file->max_addr <= file->min_addr) {
        return -1;
    }

    uint32_t span = file->max_addr - file->min_addr;
    if (span > FILE_MAX_SPAN) {
        return -1;
    }

    /* Every segment must lie entirely within min_addr .. max_addr */
    for (int i = 0; i < file->num_segments; i++) {
        const load_segment_t *seg = &file->segments[i];
        if (seg->size > 0 && !seg->data) {
            return -1;
        }
        if (seg->addr < file->min_addr ||
            (uint64_t)seg->addr + seg->size > file->max_addr) {
            return -1;
        }
    }

    uint8_t *data = malloc(span);
    if (!data) {
        fprintf(stderr, "Error: Out of memory\n");
        return -1;
    }

    /* Initialize with 0xFF (erased flash value) */
    memset(data, 0xFF, span);

    /* Copy all segments */
    for (int i = 0; i < file->num_segments; i++) {
        if (file->segments[i].size > 0) {
            uint32_t offset = file->segments[i].addr - file->min_addr;
            memcpy(data + offset, file->segments[i].data, file->segments[i].size);
        }
    }

    *base_addr = file->min_addr;
    *data_out = data;
    *size_out = span;

    return 0;
}