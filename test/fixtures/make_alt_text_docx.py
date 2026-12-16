#!/usr/bin/env python3
"""Build alt_text.docx: one image per case, so the readers' alt text and title can be tested.

wp:docPr carries the alt text (descr) and the title (title) of a DOCX image. Each paragraph
below is one case; a short text paragraph before it ("case: <name>") names it.
alt_text.odt is made from this file by LibreOffice, not by hand:

    soffice --headless -env:UserInstallation=file:///<scratch>/lo-profile \
        --convert-to odt --outdir <scratch>/out test/fixtures/alt_text.docx

The members other than word/document.xml come from rich.docx unchanged.

    python3 test/fixtures/make_alt_text_docx.py
"""

import zipfile
from pathlib import Path
from xml.sax.saxutils import quoteattr

HERE = Path(__file__).resolve().parent
SOURCE = HERE / "rich.docx"
TARGET = HERE / "alt_text.docx"

# (name, descr, title). None leaves the attribute out; "" writes it empty.
CASES = [
    ("alt-only", "Alt only", None),
    ("title-only", None, "Title only"),
    ("both", "Alt both", "Title both"),
    ("none", None, None),
    ("empty", "", ""),
    ("entities", 'Fish & chips <b> "quoted" café 鴨', "Ünï & <t>"),
    ("line-break", "first line\nsecond line", None),
]


def drawing(doc_id, descr, title):
    attrs = ""
    if descr is not None:
        attrs += " descr=" + quoteattr(descr, {"\n": "&#10;"})
    if title is not None:
        attrs += " title=" + quoteattr(title, {"\n": "&#10;"})
    return (
        '<w:r><w:drawing><wp:inline><wp:extent cx="12700" cy="12700" />'
        '<wp:effectExtent b="0" l="0" r="0" t="0" />'
        f'<wp:docPr{attrs} id="{doc_id}" name="Picture" />'
        '<a:graphic><a:graphicData uri="http://schemas.openxmlformats.org/drawingml/2006/picture">'
        '<pic:pic><pic:nvPicPr><pic:cNvPr id="0" name="Picture" /><pic:cNvPicPr /></pic:nvPicPr>'
        '<pic:blipFill><a:blip r:embed="rId20" /><a:stretch><a:fillRect /></a:stretch></pic:blipFill>'
        '<pic:spPr><a:xfrm><a:off x="0" y="0" /><a:ext cx="12700" cy="12700" /></a:xfrm>'
        '<a:prstGeom prst="rect"><a:avLst /></a:prstGeom></pic:spPr></pic:pic>'
        "</a:graphicData></a:graphic></wp:inline></w:drawing></w:r>"
    )


def para(inner):
    return f"<w:p>{inner}</w:p>"


def label(name):
    return para(f'<w:r><w:t xml:space="preserve">case: {name}</w:t></w:r>')


def body():
    out, n = [], 100
    for name, descr, title in CASES:
        n += 1
        out.append(label(name))
        out.append(para(drawing(n, descr, title)))
    # Two images in one paragraph.
    out.append(label("two-in-one"))
    out.append(para(drawing(201, "First of two", None) + drawing(202, "Second of two", "T2")))
    # An image in a table cell.
    out.append(label("table-cell"))
    out.append(
        "<w:tbl><w:tblPr><w:tblW w:type=\"auto\" w:w=\"0\" /></w:tblPr>"
        '<w:tblGrid><w:gridCol w:w="3960" /><w:gridCol w:w="3960" /></w:tblGrid>'
        "<w:tr><w:tc><w:tcPr /><w:p><w:r><w:t>cell text</w:t></w:r></w:p></w:tc>"
        "<w:tc><w:tcPr />" + para(drawing(203, "In a cell", "Cell title")) + "</w:tc></w:tr></w:tbl>"
    )
    out.append(para(""))
    return "".join(out)


def main():
    with zipfile.ZipFile(SOURCE) as src, zipfile.ZipFile(TARGET, "w", zipfile.ZIP_DEFLATED) as dst:
        for info in src.infolist():
            data = src.read(info.filename)
            if info.filename == "word/document.xml":
                text = data.decode("utf-8")
                head = text[: text.index("<w:body>") + len("<w:body>")]
                data = (head + body() + "<w:sectPr /></w:body></w:document>").encode("utf-8")
            zi = zipfile.ZipInfo(info.filename, date_time=(1980, 1, 1, 0, 0, 0))
            zi.compress_type = zipfile.ZIP_DEFLATED
            dst.writestr(zi, data)


if __name__ == "__main__":
    main()
