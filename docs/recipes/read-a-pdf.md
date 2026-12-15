# Read a PDF as headings and paragraphs

Use this to query the text of a PDF by heading and section.

## Install

```sql
INSTALL pdf FROM community;
LOAD pdf;
INSTALL panduck FROM community;
LOAD panduck;
INSTALL duck_block_utils FROM community;
LOAD duck_block_utils;
```

## Make the input

This writes a one-page PDF with two heading sizes.

```bash
cat > make_pdf.py <<'EOF'
def pdf(path, lines):
    body = "".join("BT /F1 %d Tf 72 %d Td (%s) Tj ET\n" % (size, y, text) for size, y, text in lines)
    objs = ["<< /Type /Catalog /Pages 2 0 R >>", "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 5 0 R >> >> /Contents 4 0 R >>",
            "<< /Length %d >>\nstream\n%sendstream" % (len(body), body),
            "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"]
    out, offsets = b"%PDF-1.4\n", []
    for n, obj in enumerate(objs, 1):
        offsets.append(len(out))
        out += ("%d 0 obj\n%s\nendobj\n" % (n, obj)).encode()
    xref = len(out)
    out += ("xref\n0 %d\n0000000000 65535 f \n" % (len(objs) + 1)).encode()
    out += "".join("%010d 00000 n \n" % o for o in offsets).encode()
    out += ("trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (len(objs) + 1, xref)).encode()
    open(path, "wb").write(out)
pdf("report.pdf", [(24, 720, "Quarterly report"), (12, 690, "Sales rose in the north."), (12, 674, "Costs stayed flat."),
                   (18, 640, "Risks"), (12, 610, "One supplier provides all parts.")])
EOF
python3 make_pdf.py
```

## Query

```sql
SELECT element_type, content, attributes
FROM read_panduck_doc('report.pdf')
ORDER BY element_order;

SELECT level, title FROM doc_toc('report.pdf');

SELECT element_type, content FROM doc_section('report.pdf', 'Risks');
```

## Output

```text
┌──────────────┬─────────────────────────────────────────────┬───────────────────┐
│ element_type │                   content                   │    attributes     │
├──────────────┼─────────────────────────────────────────────┼───────────────────┤
│ page_break   │ NULL                                        │ {page_number=1}   │
│ heading      │ Quarterly report                            │ {heading_level=1} │
│ paragraph    │ Sales rose in the north. Costs stayed flat. │ {}                │
│ heading      │ Risks                                       │ {heading_level=2} │
│ paragraph    │ One supplier provides all parts.            │ {}                │
└──────────────┴─────────────────────────────────────────────┴───────────────────┘
┌───────┬──────────────────┐
│ level │      title       │
├───────┼──────────────────┤
│ 1     │ Quarterly report │
│ 2     │ Risks            │
└───────┴──────────────────┘
┌──────────────┬──────────────────────────────────┐
│ element_type │             content              │
├──────────────┼──────────────────────────────────┤
│ heading      │ Risks                            │
│ paragraph    │ One supplier provides all parts. │
└──────────────┴──────────────────────────────────┘
```

## Notes and limits

- panduck does not bundle a PDF reader. Install `pdf` and load it before you read.
- Here a larger font became a heading, and the larger of the two sizes became level 1.
- Lines of one paragraph are joined with a space.
- `read_pdf_blocks('report.pdf', pages := '2-5')` reads part of a file (the page range is not tested on this page).

Combines with: `pdf`, `duck_block_utils`.

Tested on DuckDB 2.0.1, panduck 0.15.0, duck_block_utils 4.3.0, pdf f865cac96a (community builds).
