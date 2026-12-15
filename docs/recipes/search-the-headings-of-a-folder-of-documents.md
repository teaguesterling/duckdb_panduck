# Search the headings of a folder of DOCX files

Use this to find which document has a topic, and to read that section.

## Install

```sql
INSTALL panduck FROM community;
LOAD panduck;
INSTALL duck_block_utils FROM community;
LOAD duck_block_utils;
```

## Make the input

This needs `pandoc`, only to make the sample files.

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
-- Every heading in every file
SELECT filename, attributes['heading_level'] AS rank, content AS heading
FROM read_panduck_doc('reports/*.docx', filename := true)
WHERE element_type = 'heading'
ORDER BY filename, element_order;

-- Which files have a heading with this word?
SELECT filename, content AS heading
FROM read_panduck_doc('reports/*.docx', filename := true)
WHERE element_type = 'heading' AND content ILIKE '%retention%'
ORDER BY filename;

-- The table of contents of one file
SELECT level, title, id FROM doc_toc('reports/restore.docx');

-- The section that contains a phrase
SELECT element_type, content FROM doc_search_sections('reports/restore.docx', 'restore log');
```

## Output

```text
┌──────────────────────┬──────┬──────────────┐
│       filename       │ rank │   heading    │
├──────────────────────┼──────┼──────────────┤
│ reports/backup.docx  │ 1    │ Backup plan  │
│ reports/backup.docx  │ 2    │ Retention    │
│ reports/restore.docx │ 1    │ Restore plan │
│ reports/restore.docx │ 2    │ Retention    │
│ reports/restore.docx │ 2    │ Steps        │
└──────────────────────┴──────┴──────────────┘
┌──────────────────────┬───────────┐
│       filename       │  heading  │
├──────────────────────┼───────────┤
│ reports/backup.docx  │ Retention │
│ reports/restore.docx │ Retention │
└──────────────────────┴───────────┘
┌───────┬──────────────┬──────────────┐
│ level │    title     │      id      │
├───────┼──────────────┼──────────────┤
│ 1     │ Restore plan │ restore-plan │
│ 2     │ Retention    │ retention    │
│ 2     │ Steps        │ steps        │
└───────┴──────────────┴──────────────┘
┌──────────────┬───────────────────────────────────────┐
│ element_type │                content                │
├──────────────┼───────────────────────────────────────┤
│ heading      │ Retention                             │
│ paragraph    │ Keep the last restore log for a year. │
└──────────────┴───────────────────────────────────────┘
```

## Notes and limits

- `doc_search_sections`, `doc_toc` and `doc_section` take one file. For a folder, use `read_panduck_doc` with `filename := true`.
- The heading rank is `attributes['heading_level']`. The `level` column of `read_panduck_doc` is the nesting depth.
- `doc_toc` needs `duck_block_utils`. Without it, the error names the missing extension.

Combines with: `duck_block_utils`.

Tested on DuckDB 2.0.1, panduck 0.15.0, duck_block_utils 4.3.0 (community builds).
