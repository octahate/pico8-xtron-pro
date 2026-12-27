#!/usr/bin/env python3
"""
upload_p8_carts.py — Safe USB CDC uploader for PICO-8 (.p8 and .p8.png) carts
onto the Ovobot Xtron Pro's 16 MB external W25Q128 SPI flash.

Usage:
  python3 tools/upload_p8_carts.py --dry-run
  python3 tools/upload_p8_carts.py                  # uploads all *.p8 and *.p8.png in carts/
  python3 tools/upload_p8_carts.py celeste.p8 ...

Zero external Python dependencies! Decodes both .p8 text carts and .p8.png
steganographic PNG carts automatically, and NEVER touches Xtron Pro apps,
Arduboy FX ("ABFXCART"), or Game Boy ("GBROMS01"/"GBSAVE01") blocks.
"""

import argparse
import glob
import os
import select
import struct
import sys
import termios
import time
import zlib
from pathlib import Path

CHUNK_MAX = 253 * 256  # 64,768 bytes per 64 KB block
PACK_HDR_SIZE = 4096   # 4 KB header (up to 63 carts)
ROM_DATA_SIZE = 0x4300 # 17,152 bytes (gfx + map + gff + music + sfx)


def _inline_includes(lua_lines: list[str], base_dir: Path, seen: set[Path] | None = None) -> list[str]:
    if seen is None:
        seen = set()
    out: list[str] = []
    for line in lua_lines:
        stripped = line.strip()
        if stripped.startswith("#include "):
            inc_name = stripped[9:].strip().strip('"').strip("'")
            inc_path = (base_dir / inc_name).resolve()
            if inc_path.is_file() and inc_path not in seen:
                seen.add(inc_path)
                inc_text = inc_path.read_text(encoding="utf-8", errors="ignore")
                # If included file is a .p8 cart, extract only its __lua__ section
                if "__lua__" in inc_text:
                    sub_lines = []
                    in_lua = False
                    for rl in inc_text.splitlines():
                        s = rl.rstrip("\r\n")
                        if s in ("__lua__", "__gfx__", "__gff__", "__label__", "__map__", "__sfx__", "__music__"):
                            in_lua = (s == "__lua__")
                            continue
                        if in_lua:
                            sub_lines.append(s)
                else:
                    sub_lines = [rl.rstrip("\r\n") for rl in inc_text.splitlines()]
                out.extend(_inline_includes(sub_lines, inc_path.parent, seen))
                continue
        out.append(line)
    return out


# ---- Pure-Python .p8 text cart parser ----
def parse_p8_text(text: str, base_dir: Path | None = None) -> tuple[bytes, bytes]:
    ram = bytearray(ROM_DATA_SIZE)
    section = None
    lua_lines = []
    gfx_y = 0
    gff_idx = 0
    map_y = 0
    sfx_idx = 0
    mus_idx = 0

    for raw_line in text.splitlines():
        line = raw_line.rstrip("\r\n")
        if line in ("__lua__", "__gfx__", "__gff__", "__label__", "__map__", "__sfx__", "__music__"):
            section = line
            continue
        if section == "__lua__":
            lua_lines.append(line)
        elif section == "__gfx__" and gfx_y < 128:
            s = line.strip()
            if len(s) >= 2:
                for x in range(0, min(len(s), 128), 2):
                    lo = int(s[x], 16)
                    hi = int(s[x + 1], 16) if x + 1 < len(s) else 0
                    ram[gfx_y * 64 + (x >> 1)] = lo | (hi << 4)
                gfx_y += 1
        elif section == "__gff__" and gff_idx < 256:
            s = line.strip()
            for i in range(0, len(s), 2):
                if gff_idx < 256 and i + 1 < len(s):
                    ram[0x3000 + gff_idx] = int(s[i : i + 2], 16)
                    gff_idx += 1
        elif section == "__map__" and map_y < 32:
            s = line.strip()
            for x in range(0, min(len(s), 256), 2):
                ram[0x2000 + map_y * 128 + (x >> 1)] = int(s[x : x + 2], 16)
            map_y += 1
        elif section == "__sfx__" and sfx_idx < 64:
            s = line.strip()
            if len(s) >= 168:
                base = 0x3200 + sfx_idx * 68
                ram[base + 64] = int(s[0:2], 16)   # editor mode
                ram[base + 65] = int(s[2:4], 16)   # speed
                ram[base + 66] = int(s[4:6], 16)   # loop start
                ram[base + 67] = int(s[6:8], 16)   # loop end
                for n in range(32):
                    ns = s[8 + n * 5 : 8 + (n + 1) * 5]
                    pitch = int(ns[0:2], 16) & 0x3F
                    wave  = int(ns[2], 16) & 0x07
                    vol   = int(ns[3], 16) & 0x07
                    eff   = int(ns[4], 16) & 0x07
                    word = pitch | (wave << 6) | (vol << 9) | (eff << 12)
                    ram[base + n * 2] = word & 0xFF
                    ram[base + n * 2 + 1] = (word >> 8) & 0xFF
                sfx_idx += 1
        elif section == "__music__" and mus_idx < 64:
            s = line.strip()
            if len(s) >= 11:
                flags = int(s[0:2], 16)
                ch = [int(s[3 + i * 2 : 5 + i * 2], 16) for i in range(4)]
                base = 0x3100 + mus_idx * 4
                for i in range(4):
                    bit = 0x80 if (flags & (1 << i)) else 0
                    ram[base + i] = (ch[i] & 0x7F) | bit
                mus_idx += 1

    if base_dir is not None:
        lua_lines = _inline_includes(lua_lines, base_dir)
    lua_src = ("\n".join(lua_lines) + "\n").encode("utf-8", errors="ignore")
    return bytes(ram), lua_src


# ---- Pure-Python .p8.png decoder (PNG RGBA + LSB stego + :c: / pxa decompression) ----
def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    return b if pb <= pc else c


def _decode_png_rgba(data: bytes) -> bytes:
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("Not a PNG file")
    pos = 8
    w = h = bit_depth = color_type = 0
    idat = bytearray()
    while pos < len(data):
        length = struct.unpack_from(">I", data, pos)[0]
        ctype = data[pos + 4 : pos + 8]
        chunk = data[pos + 8 : pos + 8 + length]
        pos += 12 + length
        if ctype == b"IHDR":
            w, h, bit_depth, color_type = struct.unpack_from(">IIBB", chunk, 0)
        elif ctype == b"IDAT":
            idat.extend(chunk)
        elif ctype == b"IEND":
            break
    if bit_depth != 8 or color_type != 6:
        raise ValueError(f"Unsupported PNG format (depth={bit_depth}, type={color_type}; expected 8-bit RGBA)")
    raw = zlib.decompress(bytes(idat))
    stride = w * 4
    out = bytearray(h * stride)
    prev = bytes(stride)
    for y in range(h):
        ft = raw[y * (stride + 1)]
        row = bytearray(raw[y * (stride + 1) + 1 : (y + 1) * (stride + 1)])
        if ft == 1:
            for i in range(4, stride):
                row[i] = (row[i] + row[i - 4]) & 0xFF
        elif ft == 2:
            for i in range(stride):
                row[i] = (row[i] + prev[i]) & 0xFF
        elif ft == 3:
            for i in range(stride):
                a = row[i - 4] if i >= 4 else 0
                row[i] = (row[i] + ((a + prev[i]) >> 1)) & 0xFF
        elif ft == 4:
            for i in range(stride):
                a = row[i - 4] if i >= 4 else 0
                b = prev[i]
                c = prev[i - 4] if i >= 4 else 0
                row[i] = (row[i] + _paeth(a, b, c)) & 0xFF
        out[y * stride : (y + 1) * stride] = row
        prev = bytes(row)
    return bytes(out)


def _decompress_p8_code(code_bytes: bytes) -> bytes:
    if code_bytes[:4] == b":c:\x00":
        # Legacy PICO-8 :c: LZ compression
        LUT = "\n 0123456789abcdefghijklmnopqrstuvwxyz!#%(){}[]<>+=/*:;.,~_"
        decomp_len = (code_bytes[4] << 8) | code_bytes[5]
        out = bytearray()
        i = 8
        while i < len(code_bytes) and len(out) < decomp_len:
            b = code_bytes[i]
            i += 1
            if b == 0x00:
                if i < len(code_bytes):
                    out.append(code_bytes[i])
                    i += 1
            elif b <= 0x3B:
                out.append(ord(LUT[b - 1]))
            else:
                if i >= len(code_bytes):
                    break
                b2 = code_bytes[i]
                i += 1
                offset = ((b - 0x3C) << 4) | (b2 & 0x0F)
                length = (b2 >> 4) + 2
                start = len(out) - offset
                for k in range(length):
                    if 0 <= start + k < len(out):
                        out.append(out[start + k])
        return bytes(out)
    elif code_bytes[:4] == b"\x00pxa":
        # PICO-8 0.2.0+ pxa bit-stream compression
        decomp_len = (code_bytes[4] << 8) | code_bytes[5]
        mtf = list(range(256))
        bit_pos = 64  # start at byte 8

        def get_bit() -> int:
            nonlocal bit_pos
            b = (code_bytes[bit_pos >> 3] >> (bit_pos & 7)) & 1
            bit_pos += 1
            return b

        def get_bits(n: int) -> int:
            v = 0
            for k in range(n):
                v |= get_bit() << k
            return v

        out = bytearray()
        while len(out) < decomp_len and (bit_pos >> 3) < len(code_bytes):
            if get_bit() == 1:
                # Unary + bits index into move-to-front table
                u = 0
                while get_bit() == 1:
                    u += 1
                idx = get_bits(4 + u) + ((1 << (4 + u)) - 16)
                ch = mtf[idx]
                mtf.pop(idx)
                mtf.insert(0, ch)
                out.append(ch)
            else:
                obits = 15 if get_bit() == 1 else (10 if get_bit() == 1 else 5)
                offset = get_bits(obits) + 1
                if offset == 1 and obits == 10:
                    # Raw uncompressed block until 0x00
                    while True:
                        c = get_bits(8)
                        if c == 0:
                            break
                        out.append(c)
                    continue
                length = 3
                while True:
                    part = get_bits(3)
                    length += part
                    if part != 7:
                        break
                start = len(out) - offset
                for k in range(length):
                    if 0 <= start + k < len(out):
                        out.append(out[start + k])
        return bytes(out)
    else:
        # Uncompressed null-terminated Lua
        end = code_bytes.find(b"\x00")
        return code_bytes[:end] if end >= 0 else code_bytes


def parse_p8_png(data: bytes) -> tuple[bytes, bytes]:
    rgba = _decode_png_rgba(data)
    raw = bytearray(0x8005)
    for i in range(min(len(raw), len(rgba) // 4)):
        r, g, b, a = rgba[i * 4 : i * 4 + 4]
        raw[i] = ((a & 3) << 6) | ((r & 3) << 4) | ((g & 3) << 2) | (b & 3)
    rom_data = bytes(raw[:ROM_DATA_SIZE])
    lua_src = _decompress_p8_code(bytes(raw[ROM_DATA_SIZE:0x8000]))
    return rom_data, lua_src


def load_cart(path: Path) -> tuple[str, bytes, bytes]:
    raw = path.read_bytes()
    if path.name.lower().endswith(".p8.png") or raw[:8] == b"\x89PNG\r\n\x1a\n":
        rom_data, lua_src = parse_p8_png(raw)
        stem = path.name[:-7] if path.name.lower().endswith(".p8.png") else path.stem
    else:
        rom_data, lua_src = parse_p8_text(raw.decode("utf-8", errors="ignore"), path.parent)
        stem = path.stem
    name = stem.upper().replace("_", " ").replace("-", " ")[:31]
    return name, rom_data, lua_src


def build_pack(cart_paths: list[Path]) -> bytes:
    if len(cart_paths) > 63:
        raise SystemExit("Maximum 63 carts per pack.")
    hdr = bytearray(b"\xFF" * PACK_HDR_SIZE)
    body = bytearray()
    entries = []
    cur_off = PACK_HDR_SIZE

    for p in cart_paths:
        name, rom_data, lua_src = load_cart(p)
        chash = zlib.crc32(rom_data + lua_src) & 0xFFFFFFFF
        print(f"  - {p.name:28s}  lua={len(lua_src):5d} B  crc={chash:08X} -> {name}")
        entries.append((name, cur_off, len(lua_src), chash))
        body.extend(rom_data)
        body.extend(lua_src)
        # Pad each cart to 256-byte boundary
        pad = (256 - (len(body) & 255)) & 255
        if pad:
            body.extend(b"\x00" * pad)
        cur_off = PACK_HDR_SIZE + len(body)

    struct.pack_into("<8sII", hdr, 0, b"P8PACK01", len(entries), 0)
    for i, (name, off, llen, chash) in enumerate(entries):
        name_b = name.encode("ascii", errors="ignore")[:31]
        struct.pack_into("<32sIII4s16x", hdr, 16 + i * 64, name_b, off, llen, chash, b"HSH1")
    return bytes(hdr) + bytes(body)


def read_pack_bytes(fd: int, offset: int, length: int) -> bytes:
    out = bytearray()
    while len(out) < length:
        take = min(length - len(out), CHUNK_MAX)
        write_all(fd, struct.pack("<cII", b"R", offset + len(out), take))
        hdr = read_exact(fd, 6, timeout=5.0)
        if hdr[:2] != b"OK":
            raise RuntimeError(f"Read failed: {hdr!r}")
        got = struct.unpack("<I", hdr[2:6])[0]
        if got == 0:
            break
        out.extend(read_exact(fd, got, timeout=10.0))
        if got < take:
            break
    return bytes(out)


def upload_chunk(fd: int, ci: int, total_size: int, chunk: bytes) -> int:
    crc = zlib.crc32(chunk) & 0xFFFFFFFF
    write_all(fd, struct.pack("<cHIII", b"W", ci, total_size, len(chunk), crc))
    if read_exact(fd, 1, timeout=5.0) != b"A":
        raise RuntimeError(f"Chunk {ci}: missing header ACK")
    for sub_off in range(0, len(chunk), 2048):
        write_all(fd, chunk[sub_off : sub_off + 2048])
        ack = read_exact(fd, 1, timeout=6.0)
        if ack != b"A":
            raise RuntimeError(f"Chunk {ci}: bad sub-packet ACK {ack!r} at sub_off={sub_off}")
    resp = read_exact(fd, 4, timeout=15.0)
    if resp[:2] != b"OK":
        err = struct.unpack("<H", resp[2:4])[0]
        raise RuntimeError(f"Chunk {ci} failed with device error {err}")
    return struct.unpack("<H", resp[2:4])[0]


def find_xtron_port() -> str:
    cands = sorted(glob.glob("/dev/ttyACM*") + glob.glob("/dev/cu.usbmodem*"))
    for p in cands:
        if "ttyACM" in p or "usbmodem" in p:
            return p
    raise SystemExit(
        "No Xtron Pro USB serial port (/dev/ttyACM* or /dev/cu.usbmodem*) found.\n"
        "Make sure your Xtron Pro is plugged in and you opened 'USB UPLOAD' in Settings!"
    )


def open_raw_serial(port: str) -> int:
    fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    attrs = termios.tcgetattr(fd)
    attrs[0] = attrs[1] = attrs[3] = 0
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    attrs[4] = attrs[5] = termios.B115200
    attrs[6][termios.VMIN] = 0
    attrs[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    termios.tcflush(fd, termios.TCIOFLUSH)
    # Drain any stale bytes from a previous aborted run
    while True:
        r, _, _ = select.select([fd], [], [], 0.05)
        if not r:
            break
        if not os.read(fd, 1024):
            break
    return fd


def read_exact(fd: int, n: int, timeout: float = 5.0) -> bytes:
    buf = bytearray()
    deadline = time.monotonic() + timeout
    while len(buf) < n:
        rem = deadline - time.monotonic()
        if rem <= 0:
            raise TimeoutError(f"Timed out waiting for {n} bytes (got {len(buf)})")
        r, _, _ = select.select([fd], [], [], min(rem, 0.25))
        if r:
            chunk = os.read(fd, n - len(buf))
            if chunk:
                buf.extend(chunk)
    return bytes(buf)


def write_all(fd: int, data: bytes) -> None:
    view = memoryview(data)
    sent = 0
    while sent < len(data):
        _, w, _ = select.select([], [fd], [], 2.0)
        if not w:
            raise TimeoutError("Timed out writing to USB CDC")
        # Write <= 63 bytes (never a multiple of 64) + drain so macOS AppleUSBCDC
        # never emits a 0-byte ZLP that CodalUSB's UsbEndpointOut::read() ignores.
        n = os.write(fd, view[sent : sent + 63])
        if n > 0:
            sent += n
            termios.tcdrain(fd)


def query_info(fd: int) -> dict:
    write_all(fd, b"I")
    resp = read_exact(fd, 20, timeout=5.0)
    if resp[:2] != b"OK":
        raise RuntimeError(f"Unexpected INFO reply: {resp!r}")
    j0, j1, j2, _, valid_ftl, free_blk, p8_blk, other_blk, spare_blk, p8_sz = struct.unpack(
        "<BBBBHHHHHI", resp[2:]
    )
    return {
        "jedec": (j0, j1, j2), "valid_ftl": valid_ftl, "free_blocks": free_blk,
        "p8_blocks": p8_blk, "other_blocks": other_blk, "spare_blocks": spare_blk,
        "p8_total_size": p8_sz,
    }


def main() -> None:
    ap = argparse.ArgumentParser(description="Upload PICO-8 (.p8 / .p8.png) carts safely to Xtron Pro")
    ap.add_argument("carts", nargs="*", help="Paths to .p8 / .p8.png files (default: all in carts/)")
    ap.add_argument("--port", default=None, help="Serial port (default: auto-detect)")
    ap.add_argument("--dry-run", action="store_true", help="Inspect flash free space without writing")
    ap.add_argument("--replace", action="store_true", help="Wipe previous PICO-8 carts instead of appending")
    args = ap.parse_args()

    if args.carts:
        cart_paths = [Path(c) for c in args.carts]
    else:
        cart_paths = sorted(Path("carts").glob("*.p8")) + sorted(Path("carts").glob("*.p8.png"))

    if not cart_paths:
        raise SystemExit("No .p8 or .p8.png carts found! Drop carts into carts/ or pass them on the command line.")

    # Pre-load local carts and deduplicate within the folder itself by content hash
    local_carts = []
    local_seen = set()
    print(f"Scanning {len(cart_paths)} local PICO-8 cart(s):")
    for p in cart_paths:
        name, rom_data, lua_src = load_cart(p)
        chash = zlib.crc32(rom_data + lua_src) & 0xFFFFFFFF
        if chash in local_seen:
            print(f"  - {p.name:28s}  [SKIP local duplicate crc={chash:08X}]")
            continue
        local_seen.add(chash)
        local_carts.append((p.name, name, rom_data, lua_src, chash))

    port = args.port or find_xtron_port()
    print(f"\nConnecting to Xtron Pro on {port}...")
    fd = open_raw_serial(port)
    try:
        info = query_info(fd)
        j0, j1, j2 = info["jedec"]
        print(f"  SPI Flash JEDEC : {j0:02X} {j1:02X} {j2:02X}")
        print(f"  Valid FTL blocks: {info['valid_ftl']} / 256")
        print(f"  Other protected : {info['other_blocks']} blocks ({info['other_blocks'] * 64} KB) [Xtron+FX+GB]")
        print(f"  Existing PICO-8 : {info['p8_blocks']} blocks ({info['p8_blocks'] * 64} KB)")
        print(f"  Free empty      : {info['free_blocks']} blocks ({info['free_blocks'] * 64} KB)")

        if info["valid_ftl"] < 250:
            raise SystemExit("ABORT: Ovobot FTL header not valid!")

        # Incremental non-destructive mode: read existing header & skip duplicates!
        existing_entries = []
        existing_hashes = set()
        old_total = info["p8_total_size"]
        if not args.replace and info["p8_blocks"] > 0 and old_total >= PACK_HDR_SIZE:
            hdr_bytes = read_pack_bytes(fd, 0, PACK_HDR_SIZE)
            if hdr_bytes[:8] == b"P8PACK01":
                cnt = struct.unpack_from("<I", hdr_bytes, 8)[0]
                for i in range(min(cnt, 63)):
                    nm_b, off, llen, hval, hmag = struct.unpack_from("<32sIII4s", hdr_bytes, 16 + i * 64)
                    nm = nm_b.split(b"\x00", 1)[0].decode("ascii", errors="ignore")
                    if hmag != b"HSH1":
                        # Legacy entry: compute CRC32 from flash once
                        raw_item = read_pack_bytes(fd, off, ROM_DATA_SIZE + llen)
                        hval = zlib.crc32(raw_item) & 0xFFFFFFFF
                    existing_entries.append((nm, off, llen, hval))
                    existing_hashes.add(hval)
                print(f"  Found {len(existing_entries)} existing cart(s) on Xtron Pro.")

        new_carts = []
        for fname, name, rom_data, lua_src, chash in local_carts:
            if chash in existing_hashes:
                print(f"  [SKIP duplicate] {fname} (already on Xtron Pro, crc={chash:08X})")
            else:
                new_carts.append((fname, name, rom_data, lua_src, chash))

        if not new_carts:
            print("\nAll carts are already on your Xtron Pro (0 new) — nothing to upload!")
            return

        if len(existing_entries) + len(new_carts) > 63:
            raise SystemExit(f"ABORT: Total carts ({len(existing_entries) + len(new_carts)}) exceeds 63-cart limit.")

        if args.replace or not existing_entries:
            # Fresh pack upload
            hdr = bytearray(b"\xFF" * PACK_HDR_SIZE)
            body = bytearray()
            all_entries = []
            cur_off = PACK_HDR_SIZE
            for fname, name, rom_data, lua_src, chash in new_carts:
                print(f"  [ADD] {fname:28s}  lua={len(lua_src):5d} B  crc={chash:08X} -> {name}")
                all_entries.append((name, cur_off, len(lua_src), chash))
                body.extend(rom_data)
                body.extend(lua_src)
                pad = (256 - (len(body) & 255)) & 255
                if pad:
                    body.extend(b"\x00" * pad)
                cur_off = PACK_HDR_SIZE + len(body)
            struct.pack_into("<8sII", hdr, 0, b"P8PACK01", len(all_entries), 0)
            for i, (name, off, llen, chash) in enumerate(all_entries):
                struct.pack_into("<32sIII4s16x", hdr, 16 + i * 64, name.encode("ascii", errors="ignore")[:31], off, llen, chash, b"HSH1")
            pack = bytes(hdr) + bytes(body)
            needed_chunks = (len(pack) + CHUNK_MAX - 1) // CHUNK_MAX
            avail = info["free_blocks"] + info["p8_blocks"]
            print(f"  Pack to upload  : {len(pack):,} bytes ({needed_chunks} blocks needed, 6 blocks kept free)")
            if args.dry_run:
                print("\nDRY-RUN OK!" if avail >= needed_chunks + 6 else f"\nDRY-RUN WARNING: Need {needed_chunks + 6} blocks, have {avail}.")
                return
            if avail < needed_chunks + 6:
                raise SystemExit(f"ABORT: Not enough free blocks ({avail} available, need {needed_chunks + 6}).")
            if info["p8_blocks"] > 0:
                print(f"\nClearing {info['p8_blocks']} previous P8CART block(s)...")
                write_all(fd, b"C")
                if read_exact(fd, 2, timeout=30.0) != b"OK":
                    raise RuntimeError("Clear failed")
            print(f"\nUploading {needed_chunks} chunk(s)...")
            t0 = time.monotonic()
            for ci in range(needed_chunks):
                chunk = pack[ci * CHUNK_MAX : (ci + 1) * CHUNK_MAX]
                phys = upload_chunk(fd, ci, len(pack), chunk)
                rate = ((ci + 1) * CHUNK_MAX) / max(time.monotonic() - t0, 0.01) / 1024.0
                print(f"\r  Chunk {ci + 1:3d}/{needed_chunks} -> block {phys:3d}  ({rate:5.1f} KB/s)", end="", flush=True)
        else:
            # Incremental append: preserve all existing carts untouched!
            append_off = (old_total + 255) & ~255
            append_body = bytearray(b"\x00" * (append_off - old_total))
            all_entries = list(existing_entries)
            cur_off = append_off
            for fname, name, rom_data, lua_src, chash in new_carts:
                print(f"  [APPEND] {fname:26s}  lua={len(lua_src):5d} B  crc={chash:08X} -> {name}")
                all_entries.append((name, cur_off, len(lua_src), chash))
                append_body.extend(rom_data)
                append_body.extend(lua_src)
                pad = (256 - (len(append_body) & 255)) & 255
                if pad:
                    append_body.extend(b"\x00" * pad)
                cur_off = old_total + len(append_body)

            new_total = cur_off
            old_chunks = (old_total + CHUNK_MAX - 1) // CHUNK_MAX
            new_chunks = (new_total + CHUNK_MAX - 1) // CHUNK_MAX
            extra_blocks = max(0, new_chunks - old_chunks)
            print(f"  Appending {len(new_carts)} new cart(s): +{len(append_body):,} bytes (+{extra_blocks} new block(s))")
            if args.dry_run:
                print("\nDRY-RUN OK!" if info["free_blocks"] >= extra_blocks + 6 else f"\nDRY-RUN WARNING: Need {extra_blocks + 6} free blocks.")
                return
            if info["free_blocks"] < extra_blocks + 6:
                raise SystemExit(f"ABORT: Not enough free blocks ({info['free_blocks']} free, need {extra_blocks + 6}).")

            # Build updated 4 KB header
            new_hdr = bytearray(b"\xFF" * PACK_HDR_SIZE)
            struct.pack_into("<8sII", new_hdr, 0, b"P8PACK01", len(all_entries), 0)
            for i, (name, off, llen, chash) in enumerate(all_entries):
                struct.pack_into("<32sIII4s16x", new_hdr, 16 + i * 64, name.encode("ascii", errors="ignore")[:31], off, llen, chash, b"HSH1")

            # Read existing chunk 0 (and last partial chunk if different from chunk 0)
            first_old = read_pack_bytes(fd, 0, min(old_total, CHUNK_MAX))
            last_ci = old_chunks - 1
            last_old = first_old if last_ci == 0 else read_pack_bytes(fd, last_ci * CHUNK_MAX, old_total - last_ci * CHUNK_MAX)

            # Upload tail chunks (last_ci .. new_chunks-1)
            tail_stream = bytearray(last_old) + append_body
            if last_ci == 0:
                tail_stream[:PACK_HDR_SIZE] = new_hdr
            t0 = time.monotonic()
            for ci in range(last_ci, new_chunks):
                rel = (ci - last_ci) * CHUNK_MAX
                chunk = bytes(tail_stream[rel : rel + CHUNK_MAX])
                phys = upload_chunk(fd, ci, new_total, chunk)
                print(f"\r  Updated chunk {ci + 1:3d}/{new_chunks} -> block {phys:3d}", end="", flush=True)
            # Update chunk 0 header if last_ci > 0
            if last_ci > 0:
                c0 = bytearray(first_old)
                c0[:PACK_HDR_SIZE] = new_hdr
                phys = upload_chunk(fd, 0, new_total, bytes(c0))
                print(f"\r  Updated header chunk 1/{new_chunks} -> block {phys:3d}", end="", flush=True)

        print("\nVerifying stored PICO-8 carts on Xtron Pro...")
        write_all(fd, b"V")
        vresp = read_exact(fd, 6, timeout=10.0)
        if vresp[:2] != b"OK":
            raise RuntimeError(f"Verify failed: {vresp!r}")
        v_blocks, v_carts = struct.unpack("<HH", vresp[2:6])
        print(f"SUCCESS! Verified {v_blocks} blocks and {v_carts} PICO-8 cart(s) on your Xtron Pro!")
    finally:
        os.close(fd)


if __name__ == "__main__":
    main()
