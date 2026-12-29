#!/usr/bin/env python3
"""Build the epub fixtures for "a spine part that fails to extract raises" (duckeye#74).

Three small books, each two chapters. c1.xhtml is honest. c2.xhtml is the case:

  epub_part_lying.epub    c2 declares 2000 bytes in both headers but its deflate stream
                          holds 3 MiB (it compresses to a few KB). Ordinary ZIP.
  epub_part_lying64.epub  the same, with zip64 sentinels (0xFFFFFFFF) and a zip64 extra
                          field in both headers, the way a zip64 writer lays it out.
  epub_part_missing.epub  the spine names c2, but the archive has no such member.

The first two must raise an IO Error naming the part. The third must still read c1.
Python's zipfile cannot write a member whose declared size is wrong, so the bytes are
laid out by hand. They sit in test/fixtures/malformed/ because two are refused.

    python3 test/fixtures/make_epub_part_fail_epub.py
"""

import struct
import zlib
from pathlib import Path

OUT = Path(__file__).resolve().parent / "malformed"
DOS_TIME, DOS_DATE = 0, (0 << 9) | (1 << 5) | 1

CONTAINER = b"""<?xml version="1.0"?>
<container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container">
<rootfiles><rootfile full-path="OEBPS/content.opf" media-type="application/oebps-package+xml"/></rootfiles>
</container>
"""
OPF = b"""<?xml version="1.0"?>
<package version="3.0" xmlns="http://www.idpf.org/2007/opf" unique-identifier="id">
<metadata xmlns:dc="http://purl.org/dc/elements/1.1/"><dc:identifier id="id">urn:x</dc:identifier>
<dc:title>Part fail</dc:title><dc:language>en</dc:language></metadata>
<manifest><item id="c1" href="c1.xhtml" media-type="application/xhtml+xml"/>
<item id="c2" href="c2.xhtml" media-type="application/xhtml+xml"/></manifest>
<spine><itemref idref="c1"/><itemref idref="c2"/></spine>
</package>
"""
C1 = b'<html xmlns="http://www.w3.org/1999/xhtml"><body><p>first chapter reads</p></body></html>'
# 3 MiB of a valid-looking page body: compresses to a few KB, so the fixture stays small.
C2_REAL = b'<html xmlns="http://www.w3.org/1999/xhtml"><body><p>' + b"a" * (3 << 20) + b"</p></body></html>"


def deflate(data):
    c = zlib.compressobj(9, zlib.DEFLATED, -15)
    return c.compress(data) + c.flush()


def build(c2, declared_c2, zip64):
    """c2 is the bytes really compressed (None = member absent); declared_c2 the size claimed."""
    members = [
        ("META-INF/container.xml", CONTAINER, len(CONTAINER)),
        ("OEBPS/content.opf", OPF, len(OPF)),
        ("OEBPS/c1.xhtml", C1, len(C1)),
    ]
    if c2 is not None:
        members.append(("OEBPS/c2.xhtml", c2, declared_c2))
    out, central = bytearray(), bytearray()
    for name, data, usize in members:
        n = name.encode()
        comp, crc = deflate(data), zlib.crc32(data) & 0xFFFFFFFF
        big = zip64 and name == "OEBPS/c2.xhtml"
        extra = struct.pack("<HHQQ", 1, 16, usize, len(comp)) if big else b""
        csz, usz, ver = (0xFFFFFFFF, 0xFFFFFFFF, 45) if big else (len(comp), usize, 20)
        off = len(out)
        out += struct.pack("<IHHHHHIIIHH", 0x04034B50, ver, 0, 8, DOS_TIME, DOS_DATE, crc, csz, usz, len(n), len(extra))
        out += n + extra + comp
        central += struct.pack(
            "<IHHHHHHIIIHHHHHII",
            0x02014B50,
            ver,
            ver,
            0,
            8,
            DOS_TIME,
            DOS_DATE,
            crc,
            csz,
            usz,
            len(n),
            len(extra),
            0,
            0,
            0,
            0,
            off,
        )
        central += n + extra
    cd = len(out)
    out += central
    out += struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, len(members), len(members), len(central), cd, 0)
    return bytes(out)


def main():
    cases = {
        "epub_part_lying.epub": build(C2_REAL, 2000, False),
        "epub_part_lying64.epub": build(C2_REAL, 2000, True),
        "epub_part_missing.epub": build(None, 0, False),
    }
    for fname, data in cases.items():
        (OUT / fname).write_bytes(data)
        print(f"wrote {fname}: {len(data)} bytes")


if __name__ == "__main__":
    main()
