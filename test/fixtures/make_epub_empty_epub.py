#!/usr/bin/env python3
"""Build epub_empty.epub -- values that are present but empty, beside values that are absent.

Issue #107: the reader gave NULL for both. One chapter holds:

  * <pre></pre> and <pre><code></code></pre>: a code block with an empty body -> ''
  * <img alt=""> inside a paragraph: alt text written empty -> ''
  * <img> with no alt attribute, there too: no alt text at all -> NULL
  * a bullet list and the paragraph that holds the images: containers -> NULL

Regenerate with: python3 test/fixtures/make_epub_empty_epub.py
"""

import zipfile
from pathlib import Path

OUT = Path(__file__).resolve().parent / "epub_empty.epub"

CONTAINER = """<?xml version="1.0" encoding="UTF-8"?>
<container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container">
  <rootfiles>
    <rootfile full-path="OEBPS/book.opf" media-type="application/oebps-package+xml"/>
  </rootfiles>
</container>
"""

OPF = """<?xml version="1.0" encoding="UTF-8"?>
<package version="3.0" xmlns="http://www.idpf.org/2007/opf" unique-identifier="id">
  <metadata xmlns:dc="http://purl.org/dc/elements/1.1/">
    <dc:identifier id="id">urn:uuid:panduck-epub-empty</dc:identifier>
    <dc:title>Empty values</dc:title>
    <dc:language>en</dc:language>
  </metadata>
  <manifest>
    <item id="c1" href="text/ch1.xhtml" media-type="application/xhtml+xml"/>
  </manifest>
  <spine>
    <itemref idref="c1"/>
  </spine>
</package>
"""

CH1 = """<?xml version="1.0" encoding="UTF-8"?>
<html xmlns="http://www.w3.org/1999/xhtml">
<head><title>Empty</title></head>
<body>
<h1 id="empty">Empty</h1>
<pre></pre>
<pre><code></code></pre>
<pre>body</pre>
<p>Inline <img src="../media/c.png" alt=""/> and <img src="../media/d.png"/> images.</p>
<ul><li>item</li></ul>
</body>
</html>
"""


def main():
    with zipfile.ZipFile(OUT, "w") as z:
        z.writestr(zipfile.ZipInfo("mimetype", (1980, 1, 1, 0, 0, 0)), "application/epub+zip")
        for name, data in (
            ("META-INF/container.xml", CONTAINER),
            ("OEBPS/book.opf", OPF),
            ("OEBPS/text/ch1.xhtml", CH1),
        ):
            z.writestr(zipfile.ZipInfo(name, (2026, 12, 29, 0, 0, 0)), data, zipfile.ZIP_DEFLATED)


if __name__ == "__main__":
    main()
