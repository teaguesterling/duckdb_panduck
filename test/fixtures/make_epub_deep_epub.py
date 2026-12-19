#!/usr/bin/env python3
"""Build the deeply nested EPUB fixtures: epub_deep_<shape>.epub.

A book can nest elements without limit, and the reader walks them with recursion. A file
with 50 000 nested elements overflowed the stack and killed the process. Each fixture is one
chapter that nests one shape 50 000 deep (the `ok` file nests every shape 40 deep, as a
long real book might):

  p, div, list, blockquote, table, nav   rows are built: the reader refuses, with an error
                                         (written to malformed/, which the all-fixtures checks skip)
  div_128, div_129                       the limit itself: 128 nested elements read, 129 are refused
  pre                                    text is only collected: the reader keeps all of it
  ncx                                    a deep toc.ncx that no reader walks

Regenerate with: python3 test/fixtures/make_epub_deep_epub.py [outdir]
"""

import sys
import zipfile
from pathlib import Path

DEEP = 50000
OK_DEPTH = 40
LIMIT = 128  # MAX_NESTING in libpanduck/src/epub.cpp: elements, not levels of a list or table
REFUSED = ("p", "div", "list", "blockquote", "table", "nav")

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
    <dc:identifier id="id">urn:uuid:panduck-epub-deep-{name}</dc:identifier>
    <dc:title>Deep {name}</dc:title>
    <dc:language>en</dc:language>
  </metadata>
  <manifest>
    <item id="ncx" href="toc.ncx" media-type="application/x-dtbncx+xml"/>
    <item id="c1" href="deep.xhtml" media-type="application/xhtml+xml"/>
  </manifest>
  <spine toc="ncx">
    <itemref idref="c1"/>
  </spine>
</package>
"""

PAGE = """<?xml version="1.0" encoding="UTF-8"?>
<html xmlns="http://www.w3.org/1999/xhtml" xmlns:epub="http://www.idpf.org/2007/ops">
<head><title>Deep</title></head>
<body>
<h1>Deep</h1>
<p>Before.</p>
{body}
<p>After.</p>
</body>
</html>
"""

NCX = """<?xml version="1.0" encoding="UTF-8"?>
<ncx xmlns="http://www.daisy.org/z3986/2005/ncx/" version="2005-1">
<head/><docTitle><text>Deep</text></docTitle>
<navMap>{body}</navMap>
</ncx>
"""


def nest(open_tag, close_tag, n, inner="x"):
    return open_tag * n + inner + close_tag * n


def shapes(n):
    return {
        "p": "<p>" + nest("<span>", "</span>", n, "deep text") + "</p>",
        "pre": "<pre><code>" + nest("<span>", "</span>", n, "deep code") + "</code></pre>",
        "div": nest("<div>", "</div>", n, "<p>deep text</p>"),
        "list": nest("<ul><li>", "</li></ul>", n, "deep item"),
        "blockquote": nest("<blockquote>", "</blockquote>", n, "<p>deep text</p>"),
        "table": "<table><tr><td>"
        + nest("<table><tr><td>", "</td></tr></table>", n, "deep cell")
        + "</td></tr></table>",
        "nav": '<nav epub:type="toc"><ol>'
        + nest("<li><a href=\"a.xhtml\">t</a><ol>", "</ol></li>", n, "")
        + "</ol></nav>",
    }


def write(path, name, body, ncx=""):
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr(zipfile.ZipInfo("mimetype"), "application/epub+zip", zipfile.ZIP_STORED)
        z.writestr("META-INF/container.xml", CONTAINER)
        z.writestr("OEBPS/book.opf", OPF.format(name=name))
        z.writestr("OEBPS/deep.xhtml", PAGE.format(body=body))
        z.writestr("OEBPS/toc.ncx", NCX.format(body=ncx))


def main():
    out = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parent
    out.mkdir(parents=True, exist_ok=True)
    # A fixture the reader refuses by design goes in malformed/: the checks that read every
    # fixture in test/fixtures/ do not look there (see malformed/README.md).
    bad = out / "malformed"
    bad.mkdir(exist_ok=True)
    for name, body in shapes(DEEP).items():
        if name in REFUSED:
            write(bad / f"epub_deep_{name}.epub", name, body)
            print(f"wrote malformed/epub_deep_{name}.epub")
        else:
            write(out / f"epub_deep_{name}.epub", name, body)
            print(f"wrote epub_deep_{name}.epub")
    # the limit: a change of MAX_NESTING in either direction fails test/sql/epub_deep_nesting.test
    write(out / "epub_deep_div_128.epub", "div_128", nest("<div>", "</div>", LIMIT, "edge text"))
    write(bad / "epub_deep_div_129.epub", "div_129", nest("<div>", "</div>", LIMIT + 1, "edge text"))
    print("wrote epub_deep_div_128.epub, malformed/epub_deep_div_129.epub")
    ncx = nest(
        '<navPoint id="n"><navLabel><text>t</text></navLabel><content src="deep.xhtml"/>', "</navPoint>", DEEP, ""
    )
    write(out / "epub_deep_ncx.epub", "ncx", "<p>Plain chapter.</p>", ncx)
    print("wrote epub_deep_ncx.epub")
    # every shape at a depth a real book can reach, in one chapter: must read in full
    write(out / "epub_deep_ok.epub", "ok", "\n".join(shapes(OK_DEPTH).values()))
    print("wrote epub_deep_ok.epub")


if __name__ == "__main__":
    main()
