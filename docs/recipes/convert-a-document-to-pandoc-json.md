# Convert a document to Pandoc JSON

Use this to send a document that DuckDB read on to a tool that takes a Pandoc AST.

## Install

```sql
INSTALL panduck FROM community;
LOAD panduck;
```

## Make the input

This needs `pandoc` to make the sample and to check the result.

```bash
mkdir -p reports
export SOURCE_DATE_EPOCH=0
printf '# Backup plan\n\nCopy the database every night.\n\n## Retention\n\nKeep seven daily copies.\n' \
  | pandoc -o reports/backup.docx
printf '# Restore plan\n\n## Retention\n\nKeep the last restore log for a year.\n\n## Steps\n\n1. Stop the writer.\n2. Restore.\n' \
  | pandoc -o reports/restore.docx
```

## Query

```sql
-- Keep the blocks in order, and drop the trailing document metadata rows
COPY (
  SELECT panduck_blocks_to_pandoc_json(list(b ORDER BY element_order))
  FROM read_panduck_doc('reports/backup.docx') AS b
  WHERE kind = 'block'
) TO 'backup.json' (FORMAT csv, HEADER false, QUOTE '', ESCAPE '');

-- Read the result back
SELECT element_type, content, attributes['heading_level'] AS rank
FROM read_pandoc_blocks('backup.json');
```

## Output

```text
┌──────────────┬────────────────────────────────┬──────┐
│ element_type │            content             │ rank │
├──────────────┼────────────────────────────────┼──────┤
│ heading      │ Backup plan                    │ 1    │
│ paragraph    │ Copy the database every night. │ NULL │
│ heading      │ Retention                      │ 2    │
│ paragraph    │ Keep seven daily copies.       │ NULL │
└──────────────┴────────────────────────────────┴──────┘
```

## Notes and limits

- `FORMAT csv` with no quote and no escape writes the JSON string as it is.
- `list(b ORDER BY element_order)` keeps the order of the document.
- `WHERE kind = 'block'` drops the rows for the document metadata, such as the DOCX date.
- `pandoc -f json backup.json -t gfm` turns the file back into Markdown.

Tested on DuckDB 2.0.1, panduck 0.15.0 (community build).
