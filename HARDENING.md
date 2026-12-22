# File Loader Hardening Report

This document lists every defect found in the original `src/file_loader.c`
(the firmware file loader for OpenLink ColdFire), the input that triggers
it, what happened, and how it was fixed. The loader is used to read the
image that gets programmed into the target's flash, so all of these were
reachable with a hostile or merely corrupted firmware file.

The hardened loader is verified under AddressSanitizer,
UndefinedBehaviorSanitizer and LeakSanitizer by `make test`
(`tests/test_file_loader.c`), which includes hand-made hostile files and
a loop that loads thousands of randomly corrupted ones.

Severity: **critical** = memory-safety violation (overflow/OOB write),
**high** = wrong image programmed or crash-adjacent behaviour,
**medium** = silent data corruption or resource abuse.

---

## `file_load_srec` (Motorola S-Record loader)

### 1. Heap buffer overflow via 32-bit address wrap — critical

- **Trigger:** an S-record whose address is near the top of the address
  space, e.g. an `S3` record at `0xFFFFFFF0` with 32 data bytes, plus any
  record at a lower address.
- **What happened:** `max_addr = addr + data_bytes` was computed in
  `uint32_t` and wrapped (`0xFFFFFFF0 + 32 = 0x10`). With a lower-address
  record setting `min_addr`, the span `max_addr - min_addr` became small,
  a small buffer was allocated, and the second pass then wrote to
  `data[addr - min_addr + i]` with `addr ≈ 0xFFFFFFFF` — a massive
  out-of-bounds heap write.
- **Fix:** record ends are computed in 64 bits. Any record whose
  `addr + len` exceeds `0xFFFFFFFF` makes `file_load` fail (this rule is
  applied to all formats). The merged span is additionally bounded by
  `FILE_MAX_SPAN` (16 MiB, defined in `src/file_loader.h`).

### 2. Checksums were never verified — high

- **Trigger:** any record with a wrong checksum (corrupted or hostile).
- **What happened:** the loader parsed and programmed the record's data
  regardless of the checksum byte, so corrupted firmware was silently
  programmed into flash.
- **Fix:** every record is now validated: the low 8 bits of the sum of
  all bytes from the count byte to the checksum byte must be `0xFF`.
  This applies to every record type, not only data records.

### 3. Malformed lines starting with `S` were silently skipped — high

- **Trigger:** lines such as `S4...`, `SZ...`, `S` alone, `S1` with no
  count byte, a count byte that does not match the number of bytes that
  follow, a truncated record, or non-hex characters.
- **What happened:** each case hit a `continue`/`goto next_line` and the
  record vanished. The result was a silently incomplete firmware image
  (missing code/data) that still "loaded successfully". The type digit
  was also computed as `line[1] - '0'` without checking that it was a
  digit at all (a lone `S` produced a negative type).
- **Fix:** every line starting with `S` must now be a well-formed record
  or `file_load` fails: type digit 0-3 or 5-9, an even number of hex
  digits (upper or lower case), a count byte equal to the number of bytes
  that follow it, at least the count, address and checksum bytes for the
  record's type (2 address bytes for S0/S1/S5/S9, 3 for S2/S6/S8, 4 for
  S3/S7), and a correct checksum. Lines not starting with `S` (blank
  lines, comments) are still ignored.

### 4. Overlong lines were silently truncated — high

- **Trigger:** any line longer than the 1024-byte line buffer.
- **What happened:** `fgets` truncated the line and the truncated
  remainder was parsed as if it were the whole record (or skipped),
  producing wrong data or silently dropped records.
- **Fix:** the new `read_line()` helper detects a line that continues
  past the buffer (it checks the character following a full buffer: only
  end-of-file or a newline may follow) and makes `file_load` fail.

### 5. CRLF line endings were not handled — medium

- **Trigger:** a file with `\r\n` line endings.
- **What happened:** the `\r` stayed in the line buffer. The old
  position-based parsing mostly ignored it, but it corrupts any
  length/checksum validation, and the old code had no validation to corrupt.
- **Fix:** `read_line()` strips one trailing LF or CRLF from every line.

### 6. First pass and second pass could disagree — medium

- **Trigger:** a record whose address fields parse but whose data region
  contains invalid hex characters (e.g. `S1...ZZ...`).
- **What happened:** the first pass counted the record and updated
  `min_addr`/`max_addr` from its declared size, but the second pass
  stopped writing at the first invalid byte (`break`), leaving part of
  the segment unwritten — silent data corruption, and in combination with
  defect 1 an inconsistent range.
- **Fix:** both passes use the same strict parser (`srec_parse_line`),
  and all validation happens in the first pass, so the second pass can
  neither fail nor diverge.

### 7. Reads past the end of truncated lines — medium

- **Trigger:** very short lines such as `S3` (2 characters).
- **What happened:** `hex_byte(&line[4 + i * 2])` was called at positions
  past the NUL terminator, reading uninitialized stack bytes of the line
  buffer (undefined behaviour class; detected by memory checkers).
- **Fix:** the parser validates the line length before touching any
  position, so every `hex_byte()` call is inside the string, and
  `hex_byte()` short-circuits on a non-hex first character.

---

## `file_load_elf` (ELF loader)

### 8. Stack buffer overflow via `e_phentsize` — critical

- **Trigger:** an ELF file with `e_phentsize > sizeof(Elf32_Phdr)`
  (e.g. 64 or 0xFFFF).
- **What happened:** `fread(&phdr, 1, e_phentsize, f)` read up to
  `e_phentsize` attacker-controlled bytes into a 32-byte stack structure —
  a classic stack smashing vulnerability.
- **Fix:** `e_phentsize` must equal `sizeof(Elf32_Phdr)` (and
  `e_ehsize` must equal `sizeof(Elf32_Ehdr)`), otherwise `file_load`
  fails.

### 9. Uninitialized program-header fields — high

- **Trigger:** an ELF file with `e_phentsize < sizeof(Elf32_Phdr)`
  (e.g. 16, or 0).
- **What happened:** `fread` filled only part of the structure, leaving
  the remaining fields uninitialized stack garbage; the loader then used
  garbage `p_type`/`p_offset`/`p_paddr`/`p_filesz` values (and with
  `e_phentsize == 0` the read loop misbehaved).
- **Fix:** same as defect 8 — the header must be consistent with the
  structures the loader reads.

### 10. Program header table not bounds-checked — high

- **Trigger:** `e_phoff`/`e_phnum` pointing outside the file.
- **What happened:** the loader seeked to an arbitrary offset and relied
  on incidental `fread` failures; hostile tables were only rejected by
  luck, and the table could overlap segment data in confusing ways.
- **Fix:** `e_phoff + e_phnum * e_phentsize` must lie entirely within the
  file (computed in 64 bits), otherwise `file_load` fails.

### 11. Segment data not bounds-checked against the file — high

- **Trigger:** a `PT_LOAD` segment with `p_offset + p_filesz` beyond the
  end of the file.
- **What happened:** the read failed only after the segment buffer had
  already been allocated, and partial reads were reported as generic
  errors; hostile segments pointing outside the file were not explicitly
  rejected.
- **Fix:** every loadable segment must satisfy
  `p_offset + p_filesz <= file size` before anything is allocated.

### 12. Unbounded `p_filesz` allocations and `total_size` wrap — medium

- **Trigger:** a `PT_LOAD` segment with a huge `p_filesz` (up to ~4 GiB),
  or many segments whose sizes sum past 2^32.
- **What happened:** `malloc(p_filesz)` attempted an attacker-sized
  allocation (OOM / resource abuse), and `total_size += p_filesz` could
  wrap `uint32_t`.
- **Fix:** `p_filesz` larger than `FILE_MAX_SPAN` is rejected, and the
  `total_size` accumulation checks for overflow.

### 13. 32-bit overflow of `p_paddr + p_filesz` — critical

- **Trigger:** a segment at `0xFFFFFFF0` with size `0x20` (or similar).
- **What happened:** `max_addr = p_paddr + p_filesz` wrapped to a small
  value, producing a `loaded_file_t` with `max_addr < min_addr`;
  `file_get_contiguous` then mis-computed the span (see defect 16) and
  performed out-of-bounds writes.
- **Fix:** segment ends are computed in 64 bits; a segment extending past
  `0xFFFFFFFF` is rejected (same rule as all other formats).

### 14. No ELF class check — medium

- **Trigger:** a 64-bit ELF file.
- **What happened:** the loader parsed it with the 32-bit structures,
  interpreting unrelated fields as header/segment data.
- **Fix:** `e_ident[EI_CLASS]` must be `ELFCLASS32`.

---

## `file_load_bin` (raw binary loader)

### 15. `base_addr + size` could leave the 32-bit address space — high

- **Trigger:** loading a binary at a base address close to `0xFFFFFFFF`.
- **What happened:** `max_addr = base_addr + size` wrapped, yielding an
  internally inconsistent `loaded_file_t` (and a wrapped range handed to
  the flash programmer).
- **Fix:** an image whose `base_addr + size` exceeds `0xFFFFFFFF` is
  rejected.

---

## `file_get_contiguous` (segment merger)

### 16. No validation of the `loaded_file_t` — critical

- **Trigger:** an inconsistent `loaded_file_t`: NULL pointer, no
  segments, `max_addr <= min_addr`, or any segment not lying entirely
  within `min_addr .. max_addr` (this state was producible by defects 1
  and 13).
- **What happened:**
  - `max_addr < min_addr` wrapped the span to a huge value (failed
    malloc at best, huge allocation at worst); `max_addr == min_addr`
    produced a zero-size merge.
  - a segment with `addr < min_addr` computed `offset = addr - min_addr`
    which wrapped, and `memcpy` then wrote far out of bounds;
  - a segment with `addr + size > max_addr` wrote past the end of the
    merged buffer;
  - there was no upper bound on the span at all.
- **Fix:** the function now rejects NULL input, zero/missing segments,
  `max_addr <= min_addr`, a span larger than `FILE_MAX_SPAN`, any segment
  not entirely within `min_addr .. max_addr`, and any segment with
  `size > 0` but NULL data. A span of exactly `FILE_MAX_SPAN` is allowed.

---

## `file_load` (Intel HEX files)

### 17. A `.hex` file was loaded as raw binary — high

- **Trigger:** `--program firmware.hex`, for example the `firmware.hex`
  that the VS Code template's Makefile produces with `objcopy -O ihex`.
- **What happened:** Intel HEX is not a supported format, so the file
  fell through to the binary fall-back ("Unknown format, assuming
  binary") and the ASCII text of the file was loaded as the image.
- **Fix:** `file_load` refuses a file named `.hex` or `.ihex` (any case)
  with "Intel HEX files are not supported (use ELF, S-Record or
  binary)". Intel HEX is still not parsed. Detection by content is
  unchanged, so a file with another extension that happens to start
  with `:` is treated as before.

---

## Boundary semantics note

Per the task rules, data whose `address + length` is greater than `2^32`
makes `file_load` fail in every format. An image ending *exactly* at
`0x100000000` (i.e. occupying address `0xFFFFFFFF`) is also rejected:
`max_addr` is the exclusive end of the image and cannot represent
`0x100000000` in 32 bits, so accepting it would force either a wrapped
(`max_addr < min_addr`) or clamped (`max_addr` below the real end) value,
both of which produce a `loaded_file_t` that `file_get_contiguous` must
then reject as inconsistent. Rejecting keeps the invariant
"all loaded data lies within `min_addr .. max_addr`" true for every
successfully loaded file.

## What did *not* change for valid files

- Same segments, addresses, sizes, data, entry point, `min_addr`,
  `max_addr` and `total_size` for valid inputs.
- `file_detect_format` behaviour for existing extensions and the binary
  fall-back are unchanged.
- S-Record entry-point semantics are unchanged: the first S7/S8/S9
  record wins, and an entry of 0 still falls back to the lowest load
  address.
- Public function signatures are unchanged; `FILE_MAX_SPAN` was added.
- One deliberate change for a file that used to "load": a `.hex` or
  `.ihex` file is now refused instead of being loaded as raw binary
  (item 17).
