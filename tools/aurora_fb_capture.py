"""Read the J813 guest framebuffer over the m1n1 proxy and write a PNG.

WHY THIS EXISTS: until now the only way to see what the guest had on screen was
a photograph of the laptop panel.  That made every Setup-time question -- "is
there a disk", "what problem code", "what does the diagnostic file say" -- cost
a human at the keyboard, and it is unreadable for anything longer than a couple
of lines.  m1n1 already knows exactly where the guest's pixels are, and the
proxy can read target memory, so the screen is just a memory read.

HOW THE PIXELS ARE REACHABLE.  m1n1's HV does not let the guest scan out
directly.  It gives the guest a BGRA *shadow* buffer and converts it into the
real X2R10G10B10 scanout a few lines at a time (hv.c, the "fb: N lines/s" log
line).  The shadow is what Windows draws into, and hv.c maps it
MAIR_IDX_NORMAL_NC on the m1n1 side and hands the same pages to the guest, so
BOTH SIDES WRITE IT NON-CACHEABLE.  That is the property that makes this tool
simple: there is no stale-cache hazard and no dc_civac dance of the kind the
MTP telemetry decoder needs -- a proxy read returns live pixels.

It is also identity-mapped, so the address m1n1 prints is both the VA and the
physical address, and `iface.readmem` can take it verbatim.

This module runs INSIDE run_guest (via `abg hv eval`), because run_guest owns
the USB proxy for the lifetime of a boot.  It is a plain importable file rather
than a string blob so it can be read, reviewed and unit-tested on the host;
tools/aurora-screenshot.py is the CLI that injects it.
"""
from __future__ import annotations

import os
import struct
import time
import zlib

# One readmem round trip has fixed protocol cost, so ask for many rows at once
# when the rows are contiguous.  1 MiB keeps a single reply comfortably inside
# the proxy's buffers while amortising that cost over ~100 rows at 2560px.
CHUNK_BYTES = 1 << 20


def write_png(path, width, height, rows):
    """Write 8-bit RGB PNG. `rows` is an iterable of bytes-like, RGB, no filter.

    Hand-rolled rather than via Pillow: this executes inside run_guest, whose
    interpreter is m1n1's venv, and adding an imaging dependency there to save
    twenty lines would be a poor trade.
    """
    raw = bytearray()
    for row in rows:
        raw.append(0)  # filter type 0 (None)
        raw += row

    def chunk(tag, data):
        body = tag + data
        return (struct.pack(">I", len(data)) + body
                + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF))

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 6))
    png += chunk(b"IEND", b"")
    with open(path, "wb") as handle:
        handle.write(png)
    return len(png)


def bgra_to_rgb(buf, width, step=1):
    """Extract `width` RGB pixels from a BGRA scanline, taking every `step`th.

    The HV shadow is BGRA byte order (a little-endian 0xAARRGGBB u32), so the
    channels arrive B,G,R,A and the alpha byte is dropped.
    """
    out = bytearray(width * 3)
    src = 0
    stride = 4 * step
    for i in range(width):
        out[i * 3 + 0] = buf[src + 2]
        out[i * 3 + 1] = buf[src + 1]
        out[i * 3 + 2] = buf[src + 0]
        src += stride
    return bytes(out)


def x2rgb10_to_rgb(buf, width, step=1):
    """Extract `width` RGB pixels from an X2R10G10B10 scanline.

    THIS IS THE HARDWARE SCANOUT FORMAT -- what the display controller DMAs to
    the panel, and therefore what is on screen no matter who drew it: iBoot's
    logo, m1n1's own console, Mu, or a guest.

    Layout is fixed by m1n1's own converter (hv.c: `((p & 0xff) << 2) |
    (((p >> 8) & 0xff) << 12) | (((p >> 16) & 0xff) << 22)` over a BGRA
    source), i.e. B in bits 9:0, G in 19:10, R in 29:20, top two bits unused.
    Taking the high 8 bits of each 10-bit channel is exact for anything m1n1
    wrote and a clean truncation for anything iBoot wrote at full depth.
    """
    out = bytearray(width * 3)
    src = 0
    stride = 4 * step
    for i in range(width):
        word = (buf[src] | (buf[src + 1] << 8)
                | (buf[src + 2] << 16) | (buf[src + 3] << 24))
        out[i * 3 + 0] = (word >> 22) & 0xFF
        out[i * 3 + 1] = (word >> 12) & 0xFF
        out[i * 3 + 2] = (word >> 2) & 0xFF
        src += stride
    return bytes(out)


CONVERTERS = {"bgra": bgra_to_rgb, "x2rgb10": x2rgb10_to_rgb}
# Mirrors FB_CAPTURE_FMT_* in m1n1/src/fb_capture.h; used to key the host's
# hash cache to the surface it was built from.
_FORMAT_IDS = {"bgra": 1, "x2rgb10": 2}


def capture(iface, base, width, height, stride, path, step=1,
            crop=None, progress=None, fmt="bgra"):
    """Read the shadow and write `path`. Returns a summary dict.

    `step` decimates by N in BOTH axes.  It is a bandwidth control, not a
    cosmetic one: with step=1 a 2560x1664 frame is 17 MiB over USB, and only
    every Nth ROW is actually transferred, so the transfer shrinks by N (the
    column decimation is free, done here after the read).

    `crop` is (x, y, w, h) in source pixels, applied before decimation, for
    when only one region matters -- a dialog, a status line -- and the rest is
    not worth the wire time.
    """
    if step < 1:
        raise ValueError("step must be >= 1")
    convert = CONVERTERS.get(fmt)
    if convert is None:
        raise ValueError(f"unknown pixel format {fmt!r}; "
                         f"expected one of {sorted(CONVERTERS)}")
    x0, y0, cw, ch = crop if crop else (0, 0, width, height)
    if x0 < 0 or y0 < 0 or cw <= 0 or ch <= 0 \
            or x0 + cw > width or y0 + ch > height:
        raise ValueError(
            f"crop {(x0, y0, cw, ch)} outside {width}x{height} framebuffer")

    out_w = (cw + step - 1) // step
    out_h = (ch + step - 1) // step
    row_bytes = cw * 4
    started = time.time()
    transferred = 0
    rows = []

    if step == 1 and cw == width:
        # Fully contiguous: read many rows per round trip.
        rows_per_chunk = max(1, CHUNK_BYTES // stride)
        y = y0
        while y < y0 + ch:
            count = min(rows_per_chunk, y0 + ch - y)
            blob = iface.readmem(base + y * stride, count * stride)
            transferred += len(blob)
            for r in range(count):
                off = r * stride
                rows.append(convert(blob[off:off + row_bytes], out_w, 1))
            y += count
            if progress:
                progress(y - y0, ch)
    else:
        # Strided: one read per kept row is the whole point -- the skipped
        # rows must never cross the wire.
        for i in range(out_h):
            y = y0 + i * step
            blob = iface.readmem(base + y * stride + x0 * 4, row_bytes)
            transferred += len(blob)
            rows.append(convert(blob, out_w, step))
            if progress:
                progress(i + 1, out_h)

    elapsed = time.time() - started
    size = write_png(path, out_w, out_h, rows)
    return {
        "path": str(path),
        "width": out_w,
        "height": out_h,
        "source": [width, height],
        "crop": [x0, y0, cw, ch],
        "step": step,
        "format": fmt,
        "bytes_read": transferred,
        "read_seconds": round(elapsed, 2),
        "read_mib_s": round(transferred / (1 << 20) / elapsed, 2) if elapsed else None,
        "png_bytes": size,
    }


# ---------------------------------------------------------------------------
# Incremental capture, driven by m1n1's change detector (src/fb_capture.c).
#
# This is the path that makes streaming viable. A full frame is 16.25 MiB and
# stalls the guest ~2.9 s at the measured ~6 MiB/s; here the host reads a ~450
# byte header plus a 320 byte dirty bitmap, and then ONLY the tiles whose hash
# moved on the target. A static screen therefore costs under a kilobyte, and a
# moving cursor a few tens of KiB.
# ---------------------------------------------------------------------------

FB_CAPTURE_MAGIC = 0x50424346  # 'FBCP'
FB_CAPTURE_VERSION = 1
FB_CAPTURE_MAX_TILES = 2560
FB_CAPTURE_DIRTY_WORDS = (FB_CAPTURE_MAX_TILES + 31) // 32
# Mirrors the _Static_assert offsets in src/fb_capture.h. Asserted against the
# target's own magic/version rather than assumed.
_DESC_HEADER_BYTES = 104
_HASH_OFFSET = 104
_DIRTY_OFFSET = _HASH_OFFSET + 4 * FB_CAPTURE_MAX_TILES
_FMT_NAMES = {0: "none", 1: "bgra", 2: "x2rgb10"}


def read_descriptor(iface, address):
    """Header + both surface descriptions. ~104 bytes, not a frame."""
    blob = iface.readmem(address, _DESC_HEADER_BYTES)
    head = struct.unpack_from("<10I", blob, 0)
    if head[0] != FB_CAPTURE_MAGIC:
        raise RuntimeError(
            f"fb_capture magic {head[0]:#x} != {FB_CAPTURE_MAGIC:#x} at "
            f"{address:#x} -- this m1n1 has no change detector")
    if head[1] != FB_CAPTURE_VERSION:
        raise RuntimeError(
            f"fb_capture version {head[1]} != {FB_CAPTURE_VERSION}; the host "
            f"and target ABIs have diverged")

    def surface(off):
        base, w, h, stride, fmt, valid, _pad = struct.unpack_from("<Q6I", blob, off)
        return {"base": base, "width": w, "height": h, "stride": stride,
                "format": _FMT_NAMES.get(fmt, fmt), "valid": bool(valid)}

    return {
        "address": address,
        "seq": head[2], "sweeps": head[3], "tile": head[4],
        "tiles_x": head[5], "tiles_y": head[6], "tile_count": head[7],
        "hashed_format": _FMT_NAMES.get(head[8], head[8]),
        "scanout": surface(40), "shadow": surface(72),
    }


def read_dirty(iface, desc):
    """Indices of tiles that changed since the host last cleared them."""
    words = (desc["tile_count"] + 31) // 32
    blob = iface.readmem(desc["address"] + _DIRTY_OFFSET, 4 * words)
    bits = struct.unpack(f"<{words}I", blob)
    return [i for i in range(desc["tile_count"])
            if bits[i // 32] & (1 << (i % 32))]


def clear_dirty(iface, desc, indices):
    """Clear consumed bits. NOT used by the capture path -- see read_hashes().

    Kept because the dirty bitmap is part of the published ABI and a
    target-side consumer may want it, but it is the wrong acknowledgement
    mechanism for a host reading over the proxy: whole words are zeroed, so a
    bit the target set for a tile this pass did not fetch is lost, and the
    target only ever re-sets a bit when that tile's hash changes AGAIN. On a
    screen that goes static right after the change -- a dialog that finishes
    drawing, which is most of a boot sequence -- the region stays stale
    forever, not for one sweep.
    """
    words = sorted({i // 32 for i in indices})
    for word in words:
        iface.writemem(desc["address"] + _DIRTY_OFFSET + 4 * word,
                       struct.pack("<I", 0))


def read_hashes(iface, desc):
    """The target's current per-tile hashes.

    This is the acknowledgement mechanism the capture path uses instead of the
    dirty bitmap. The host keeps its own copy of the hash of every tile it has
    actually fetched and diffs; a tile is re-sent iff the two disagree.

    Race-free by construction, and the reason to prefer it:

      * nothing is written to target memory, so a lost update is impossible --
        there is no shared word for the host and EL2 to clobber;
      * it is also strictly less intrusive, which matters for a capture path
        whose whole point is being undetectable: pure reads, no writes into
        m1n1's own state.

    Costs 4 bytes per tile -- 4160 for this panel, ~0.7 ms on the wire, i.e.
    a quarter of ONE 64x64 tile. Not worth optimising into the bitmap.
    """
    n = desc["tile_count"]
    blob = iface.readmem(desc["address"] + _HASH_OFFSET, 4 * n)
    return list(struct.unpack(f"<{n}I", blob))


def capture_incremental(iface, address, path, frame=None, hashes=None,
                        want="auto"):
    """Fetch only what changed and write a PNG. Returns (summary, frame, hashes).

    `frame` is the host's running copy as a list of bytearray RGB rows and
    `hashes` the tile hashes it corresponds to; pass back what the previous
    call returned. Either being absent or mismatched forces a full read.
    """
    desc = read_descriptor(iface, address)
    surface = (desc["shadow"] if (want == "shadow" or
               (want == "auto" and desc["shadow"]["valid"])) else desc["scanout"])
    if not surface["valid"]:
        raise RuntimeError("no valid framebuffer surface in the descriptor")

    width, height = surface["width"], surface["height"]
    stride, tile = surface["stride"], desc["tile"]
    convert = CONVERTERS[surface["format"]]
    started = time.time()
    transferred = 0
    full = (frame is None or len(frame) != height or len(frame[0]) != width * 3
            or hashes is None or len(hashes) != desc["tile_count"])

    # Snapshot the hashes BEFORE reading pixels, never after. A tile that
    # changes mid-read then disagrees with what we store and is re-sent next
    # frame: one redundant tile. Snapshotting after would record the new hash
    # against the old pixels we actually captured, and the tile would go
    # stale until it happened to change again.
    current = read_hashes(iface, desc)
    transferred += 4 * desc["tile_count"]

    if full:
        frame = [bytearray(width * 3) for _ in range(height)]
        indices = list(range(desc["tile_count"]))
        # Contiguous whole-rows, NOT tile strips. Same pixels either way, but
        # the tile path issues one 256-byte read per tile row -- measured
        # 10.75 s against 2.9 s for the contiguous read of the same frame. On
        # a running guest that difference is the entire hazard this file
        # exists to avoid, so the one unavoidable full frame takes the fast
        # path and only the deltas go tile-wise.
        rows_per_chunk = max(1, CHUNK_BYTES // stride)
        y = 0
        while y < height:
            count = min(rows_per_chunk, height - y)
            blob = iface.readmem(surface["base"] + y * stride, count * stride)
            transferred += len(blob)
            for r in range(count):
                off = r * stride
                # bytearray, not the bytes convert() returns: the delta path
                # writes slices into these rows in place.
                frame[y + r] = bytearray(
                    convert(blob[off:off + width * 4], width, 1))
            y += count
    else:
        assert frame is not None and hashes is not None  # implied by `full`
        indices = [i for i in range(desc["tile_count"])
                   if current[i] != hashes[i]]
        for index in indices:
            ty, tx = divmod(index, desc["tiles_x"])
            x0, y0 = tx * tile, ty * tile
            tw = min(tile, width - x0)
            th = min(tile, height - y0)
            for row in range(th):
                blob = iface.readmem(
                    surface["base"] + (y0 + row) * stride + x0 * 4, tw * 4)
                transferred += len(blob)
                frame[y0 + row][x0 * 3:(x0 + tw) * 3] = convert(blob, tw, 1)

    # Acknowledge only what was fetched. Nothing is written to the target.
    if full:
        hashes = current
    else:
        assert hashes is not None
        for index in indices:
            hashes[index] = current[index]

    elapsed = time.time() - started
    # Nothing moved, so the PNG already on disk IS this frame. Re-encoding
    # 2560x1664 costs ~0.06 s and yields a byte-identical file -- and a sampler
    # that rewrites it makes every consumer re-fetch a quarter-megabyte to
    # learn nothing. On a static screen this is the common case.
    if not full and not indices and os.path.exists(path):
        size, written = os.path.getsize(path), False
    else:
        size, written = write_png(path, width, height, frame), True

    return {
        "path": str(path), "width": width, "height": height,
        # Same key capture() reports, so a consumer mapping a click back to
        # guest coordinates does not care which path produced the frame.
        "source": [width, height],
        "surface": "shadow" if surface is desc["shadow"] else "scanout",
        "format": surface["format"], "seq": desc["seq"], "sweeps": desc["sweeps"],
        "tiles_total": desc["tile_count"], "tiles_sent": len(indices),
        "full_frame": full,
        # What actually crossed the USB proxy. Distinct from png_bytes, which
        # is what the PNG happens to compress to -- reporting the latter as if
        # it were the transfer cost overstates a static frame by ~60x.
        "bytes_read": transferred,
        "read_seconds": round(elapsed, 2), "png_bytes": size,
        "png_written": written,
    }, frame, hashes


def capture_incremental_cached(iface, proxy, path, want="auto", scan_rows=0):
    """capture_incremental() with the running frame kept beside the PNG.

    The caller is a short-lived subprocess (tools/aurora-screenshot.py), so the
    host-side frame cannot live in memory between calls. It is stored as raw RGB
    next to the PNG and keyed by geometry, which is what makes the incremental
    path usable from a sampler that re-execs every frame.

    `scan_rows` drives the detector explicitly, for when no guest is running and
    nothing else advances it.
    """
    import os

    addr = proxy.request(0x1900)  # P_FB_CAPTURE_DESC
    desc = read_descriptor(iface, addr)

    # ALWAYS drive the detector -- nothing else does. m1n1 used to advance it
    # from hv_tick and the WFI idle path; that was removed because hashing
    # tiles from inside the guest's exit paths killed guests with SErrors, so
    # the scan now runs only when the host asks for it.
    #
    # This costs the guest nothing it was not already paying: with a guest
    # running the whole call sits inside an `hv eval`, which holds the guest at
    # EL2 for 0.4-1.0 s regardless, and one more proxy request disappears into
    # that.
    #
    # One request for N rows, never N requests for one row. Each proxy round
    # trip is the expensive unit -- 26 single-row calls was the difference
    # between a working sampler and the viewer's 120 s timeout.
    if scan_rows:
        proxy.request(0x1901, scan_rows)  # P_FB_CAPTURE_SCAN
        desc = read_descriptor(iface, addr)
    surface = (desc["shadow"] if (want == "shadow" or
               (want == "auto" and desc["shadow"]["valid"])) else desc["scanout"])
    cache = str(path) + ".raw"
    hcache = str(path) + ".hashes"
    expect = surface["height"] * surface["width"] * 3

    frame = None
    if os.path.exists(cache) and os.path.getsize(cache) == expect:
        blob = open(cache, "rb").read()
        row = surface["width"] * 3
        frame = [bytearray(blob[i * row:(i + 1) * row])
                 for i in range(surface["height"])]

    # Identity, not just geometry. When a guest starts, capture switches from
    # the scanout to the guest's shadow at the SAME 2560x1664 -- exactly the
    # m1n1 -> Mu transition -- so a geometry-only key would keep the old
    # surface's hashes, disagree on every tile, and drag 1040 tiles down the
    # slow per-tile path. Rebinding invalidates instead, which costs one
    # contiguous full frame and is what actually wants to happen.
    identity = struct.pack("<4sQI", b"FBHC", surface["base"],
                           _FORMAT_IDS.get(surface["format"], 0))

    hashes = None
    if frame is not None and os.path.exists(hcache) \
            and os.path.getsize(hcache) == len(identity) + 4 * desc["tile_count"]:
        blob = open(hcache, "rb").read()
        if blob[:len(identity)] == identity:
            hashes = list(struct.unpack(f"<{desc['tile_count']}I",
                                        blob[len(identity):]))

    summary, frame, hashes = capture_incremental(iface, addr, path,
                                                 frame=frame, hashes=hashes,
                                                 want=want)
    # Nothing fetched means both caches already hold exactly this state.
    if summary["tiles_sent"] or summary["full_frame"]:
        # Both halves describe the same instant; a crash between them must not
        # leave hashes claiming tiles the frame does not have. Write the frame
        # first, so a torn pair reads as "no hashes" -> full re-read, never as
        # "acknowledged but missing".
        with open(cache, "wb") as handle:
            for row in frame:
                handle.write(row)
        with open(hcache, "wb") as handle:
            handle.write(identity)
            handle.write(struct.pack(f"<{len(hashes)}I", *hashes))
    return summary
