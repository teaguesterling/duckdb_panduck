#!/usr/bin/env python3
"""Build epub_repair_linear.epub -- chapters that make a quadratic chapter repair take minutes.

The EPUB reader repairs a chapter that is not well-formed XML (RepairXhtml). A repair
that rescans the rest of the chapter for every `<` is quadratic in the chapter's size.
Three chapters, each about 500 KB and each unrepairable (an unclosed <p>), hit three
shapes of that. Together a quadratic repair needs minutes; a linear one needs
tens of milliseconds, so a time bound with a wide margin cannot pass by chance:

  * ch2: `a <b ` repeated -- a `<` that starts a name, and no `>` anywhere after it
  * ch3: `a < b ` repeated, one `>` at the end -- a `<` that starts no name (text),
         and a far `>` that a scan for the tag end finds, every time
  * ch4: `<b '` repeated, one `>` at the end -- an apostrophe opens a quoted run, so
         the scan from every second `<` ends inside it and never finds the `>`

Regenerate with: python3 test/fixtures/make_epub_repair_linear_epub.py
"""

import zipfile
from pathlib import Path

OUT = Path(__file__).resolve().parent / "epub_repair_linear.epub"
N = 100000

CONTAINER = """<?xml version="1.0"?>
<container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container">
  <rootfiles><rootfile full-path="OEBPS/content.opf" media-type="application/oebps-package+xml"/></rootfiles>
</container>"""

OPF = """<?xml version="1.0" encoding="UTF-8"?>
<package xmlns="http://www.idpf.org/2007/opf" version="3.0" unique-identifier="id">
  <metadata xmlns:dc="http://purl.org/dc/elements/1.1/">
    <dc:identifier id="id">epub-repair-linear</dc:identifier>
    <dc:title>Repair Linear</dc:title>
    <dc:language>en</dc:language>
  </metadata>
  <manifest>
    <item id="c1" href="ch1.xhtml" media-type="application/xhtml+xml"/>
    <item id="c2" href="ch2.xhtml" media-type="application/xhtml+xml"/>
    <item id="c3" href="ch3.xhtml" media-type="application/xhtml+xml"/>
    <item id="c4" href="ch4.xhtml" media-type="application/xhtml+xml"/>
  </manifest>
  <spine><itemref idref="c1"/><itemref idref="c2"/><itemref idref="c3"/><itemref idref="c4"/></spine>
</package>"""

HEAD = '<?xml version="1.0" encoding="UTF-8"?>\n<html xmlns="http://www.w3.org/1999/xhtml"><head><title>t</title></head><body>'

CH1 = HEAD + "<h1>Fine</h1><p>The first chapter parses as XML.</p></body></html>"
CH2 = HEAD + "<h1>Stray</h1><p>" + "a <b " * N
CH3 = HEAD + "<h1>Space</h1><p>" + "a < b " * N + ">"
CH4 = HEAD + "<h1>Quote</h1><p>" + "<b '" * N + ">"


def main():
    with zipfile.ZipFile(OUT, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr(zipfile.ZipInfo("mimetype"), "application/epub+zip", zipfile.ZIP_STORED)
        z.writestr("META-INF/container.xml", CONTAINER)
        z.writestr("OEBPS/content.opf", OPF)
        for name, body in (("ch1", CH1), ("ch2", CH2), ("ch3", CH3), ("ch4", CH4)):
            z.writestr(f"OEBPS/{name}.xhtml", body)
    print(f"wrote {OUT.name}")


if __name__ == "__main__":
    main()
