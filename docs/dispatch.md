# Dispatch

Two functions take a path and route it to whatever reads that format.

```sql
SELECT * FROM read_panduck_doc('report.docx');    -- duck_block rows
SELECT * FROM read_panduck_table('data.parquet'); -- rows and columns
SELECT panduck_read_blocks('report.docx');        -- LIST(duck_block)
```

## Why a table function

`read_panduck_doc` is a table function so a predicate reaches the reader. Measured on the
two shapes:

```
  table function                    scalar returning LIST
    PROJECTION                        HASH_GROUP_BY   <- a full optimisation barrier
      FILTER (element_type=…)           PROJECTION
        READ_MARKDOWN_BLOCKS              PROJECTION struct_pack(…)
                                            READ_MARKDOWN_BLOCKS
```

The scalar form materialises the whole document into one value before anything downstream
runs, and no predicate can push below the aggregate. Fine for a README; not for a 400-page
EPUB.

`panduck_read_blocks` exists for the `db_*` utilities that take a list, and orders
explicitly by `element_order` — section slicing depends on position, so the order is
guaranteed rather than incidental.

The `read_` prefix is reserved for table functions: every `read_*` name panduck registers
returns rows, except `read_pandoc_ast`. That scalar keeps the name duck_block_utils gave it,
so its callers' SQL does not change. `panduck_read_blocks` returns one value, so it takes
the `panduck_` prefix that panduck's other functions use, of every kind.

## The registry

```sql
SELECT ext, format, reader_ext, function, kind, source FROM panduck_reader_registry();
```

| column | meaning |
|---|---|
| `ext` | lowercase, dot-prefixed (`.rtf`) |
| `format` | format name; `data` means "not a document" |
| `reader_ext` | the DuckDB extension that reads it |
| `function` | the table function to call, or NULL for a built-in branch |
| `kind` | `doc` or `table` |
| `source` | `builtin` or `user` |

panduck's own formats are **derived** from `panduck_supported_extensions()` — a format
with `status='planned'` has a NULL reader and is skipped, so dispatch can never route to a
function that doesn't exist. Everything else in the registry is a claim for a format whose
extension cannot describe itself.

### A URL scheme is an extension, for registry purposes

Two registry keys are not dot-suffixes:

| key | format | what it is |
|---|---|---|
| `zim://` | `zim_article` | `zim://wiki.zim/A/Article` — ONE article, a document |
| `.zim` | `zim` | the whole archive — a corpus, and a **refusal** |

`zim://wiki.zim/A/Article` has no meaningful extension. Its dispatchable identity lives in
the *scheme*, exactly where `.docx` keeps its own, so the scheme is the key and
`panduck_format_for` matches it as one. A registry invariant asserting every key begins
with `.` fired on this and was widened to "a dot-suffix OR a `://` scheme" — the invariant
was right to fire and the rule was the thing that was too narrow.

The two keys pointing at one archive format is the substantive part. A `.zim` is thousands
of articles; "read it as a document" has no answer, so panduck **raises and names the zim
extension** rather than picking an article or concatenating them. An article resolves
through `zim_get_content` to HTML and then reads like any other HTML. Losing the corpus is
a gap; inventing a document out of one is a defect.

### `.json` does NOT route to the Pandoc AST reader

`json` is one of pandoc's own formats and it *is* the Pandoc AST, so
`read_pandoc_blocks` reaches every format pandoc can read. But `.json` is already claimed
as **data**, and dispatch cannot tell an AST from a config file by extension — the
overwhelming majority of `.json` in the world is data.

So `pandoc` is reachable by `format := 'pandoc'` and by calling the reader directly, never
by extension. Auto-routing would change what every existing `.json` read returns to serve
a rare case, which is the wrong trade in the direction that silently alters a working
query.

Lookups are pure string work with no I/O, so they answer for files that don't exist:

```sql
SELECT panduck_format_for('a.docx');   -- docx
SELECT panduck_can_read('a.nope');     -- false
SELECT panduck_supported_paths();      -- ['.arrow', '.csv', …]
```

`panduck_format_for` returns **NULL** for an unclaimed extension rather than guessing. If
it answered `code` for everything, `panduck_can_read` would be true for every path and
would mean nothing.

## Format families

A format family sends a read to a sibling extension that reads something other than a
document. Name the family and its sub-format in the `format` parameter:

```
format := name | family ':' sub-format | family
```

| family | extension | function called | the sub-format is passed as |
|---|---|---|---|
| `ast` | sitting_duck | `ast_to_blocks(src, language := sub-format)` | the named `language` parameter |
| `log` | duck_hunt | `read_duck_hunt_log(src, sub-format)` | the second positional argument |
| `transcript` | quackie_stack | `read_session(src, runtime := sub-format)` | the named `runtime` parameter |

```sql
SELECT * FROM read_panduck_doc('main.py', format := 'ast:python');
SELECT * FROM read_panduck_doc('build.log', format := 'log:cargo_build');
SELECT * FROM read_panduck_doc('ci.log', format := 'log:regexp:^ERROR');
SELECT * FROM read_panduck_doc('session.jsonl', format := 'transcript:claude-code');
SELECT * FROM doc_reader('build.log', format := 'log');
SELECT * FROM doc_table('build.log', 1, format := 'log:cargo_build');
SELECT * FROM panduck_reader_families();
```

The same value works in `read_panduck_doc`, `doc_reader`, `doc_table`, `doc_tables` and
the `FORMAT` option of `ATTACH ... (TYPE panduck)`.

The rules:

- panduck splits the value on its **first** `:` only. `log:regexp:^ERROR` gives duck_hunt
  the sub-format `regexp:^ERROR`.
- The family is case-insensitive. The sub-format is not changed, because a regexp or a path
  in it is case-sensitive.
- A bare family (`ast`, `log`, `transcript`) means "this family, sub-format auto".
- The sub-format is the extension's own name. panduck keeps no aliases and no copy of the
  extensions' value lists. Use `transcript:claude-code`, not `transcript:claude`.
- `ast:X` always goes to sitting_duck, also when `X` is a document format. `ast:html`
  parses HTML source with sitting_duck. `html` reads the page with panduck's HTML reader.
- `code` keeps its meaning: the sitting_duck fallback. It is the same reader as bare `ast`.
- No registry format name contains `:`, so no existing format value changes its meaning.
- An unknown family fails, and the error lists the families.
- If the extension is not installed, the error names it and gives the install line:
  `format 'log:cargo_build' needs duck_hunt: INSTALL duck_hunt FROM community; LOAD duck_hunt`.

Pass the extension's other parameters with `reader_params`:

```sql
SELECT * FROM read_panduck_doc('ci.log', format := 'log:pytest_text',
                               reader_params := MAP {'severity_threshold': 'warning'});
```

`filename`, `attributes` and `pages` are panduck's own options. They do not apply to a
family, and a read that sets one fails with an error.

### Logs

- panduck validates a named sub-format with duck_hunt before the read. Without this,
  `read_duck_hunt_log` reads an unknown second argument as a path. Sub-formats that start
  with `regexp:` or `config:` go to duck_hunt unchanged.
- Bare `log` runs `duck_hunt_detect_format` on the first 8 KB of the file. If no format
  matches, the read fails. duck_hunt alone returns 0 rows, which looks like a clean log.
- Before detection, panduck cuts each line of the head to 512 bytes, because the
  detector's time grows faster than linearly with the length of one line. Only a NUL byte
  makes a head binary; other invalid UTF-8 bytes become `?`. `panduck_log_head(path)`
  returns the exact text that the detector gets. A read detects once per file per query.
- duck_hunt's JSON formats (`eslint_json`, `ruff_json` and others) parse the whole
  document, so a JSON report on one line does not match when its line is cut. With bare
  `log`, when the cut head matches no format and the cut shortened a line that is one
  whole JSON value, the detector looks again at `panduck_log_json_head(path)`: the same
  head, with that line kept whole. The second look costs what duck_hunt's detector costs
  on a long line: about 2 s for an 8 KB JSON array, and up to about 7.5 s for an 8 KB
  line that is mostly one string (measured on duck_hunt v1.14.0). A log that the cut
  head matches does not pay for it.
- A read with no format takes the first look only, so the guess stays fast (under 0.2 s
  for an 8 KB head). A `.log` that holds a one-line JSON report is then not guessed: give
  `format := 'log'` or `'log:<format>'`. A JSON report larger than 8 KB is not detected
  by either look: name its format.
- `doc_table(..., format := 'log:...')` returns duck_hunt's event table as it is. A log has
  one table, so `n` is 1. `doc_tables` lists that one table without reading the file. It
  applies the same checks as `doc_table` (the policy gate, the installed extension and the
  sub-format), and fails with the same error. A missing file also fails, when
  `doc_tables` attaches the path.
- `read_panduck_doc` and `doc_reader` return duck_blocks. There is one `heading` per
  duck_hunt group (group, then scope, then unit), in the order each group first occurs.
  Under each heading there is one `paragraph` per event, which holds the event's message.
  `severity`, `ref_file`, `ref_line`, `error_code` and `test_name` are attributes of the
  paragraph, when duck_hunt gives them. A log with no groups gets one heading, named by
  its format.

### Transcripts

Bare `transcript` passes `runtime := 'auto'`. quackie_stack detects the harness, not
panduck.

### With no format

`format := 'auto'` adds one guess before the `code` fallback. If no registered reader
claims `.log`, and duck_hunt is installed and detects a format, panduck reads a `.log`
file as `log`. A guess never raises. If duck_hunt is missing or detects nothing, the read
takes the path it took before.

There is no guess for a `.jsonl` transcript. quackie_stack has no detection function, and
panduck does not check for a harness itself.

### Policy

The policy name of a family is the family: `SET panduck_disabled_readers = 'log'` closes
`log` and `log:*`. `ast` and `code` are one reader under two names, and policy treats
them as one name. A denylist that names either closes both. An allowlist that names
either admits both. When `log` is closed, the `.log` guess is off.

`panduck_reader_families()` shows the family table, with the columns `family`,
`reader_ext`, `function`, `sub_param` and `source`. The three rows are built in. It is a
separate table from `panduck_reader_registry()`, because a family is chosen by name and
never by a path. An extension cannot register its own family yet.

## Registering your own reader

```sql
CALL panduck_register_table_reader('spatial', 'st_read', ['.shp', 'geojson']);
CALL panduck_register_doc_reader('myext', 'read_my_blocks', ['.mine']);
```

Extensions normalise, so `.RTF`, `rtf` and `.rtf` are one entry. Registration **replaces**
rather than appends, so *one reader per extension* holds by construction and survives
customisation — a user entry overrides a built-in rather than competing with it.

A registered reader dispatches through the same generic branch as the built-in flat
readers: `read_panduck_doc` contains no branch naming `rtf` or `docx`. It must emit the
canonical `duck_block` schema.

Registrations are process-wide and last for the session.

## Errors name what is wrong

```sql
SELECT * FROM read_panduck_doc('data.csv');
--  panduck: data.csv is a data format, not a document. Use read_panduck_table instead.
```

The code fallback is guarded on `panduck_format_for(src) IS NULL` — genuinely unclaimed —
rather than a bare `ELSE`. A catch-all would swallow any format the registry *claims* but
dispatch has no branch for, routing it to `sitting_duck` and returning a parse tree instead
of a document: **silently wrong rather than loudly missing.** A format in that state raises
and says it is a panduck bug.

## A limitation worth knowing

Autoloading mid-statement is governed by two effects that compose:

| | direct call | inside `query()` |
|---|---|---|
| C++ function | fails | **works** |
| catalog macro | fails | fails |

A statement binds fully before it executes, so anything it names directly must already
exist — which is why every dispatch branch goes through `query()`, whose inner SQL binds at
execution. But a **macro** registered into the catalog at load time is still invisible to
the statement that triggered the load.

`sitting_duck`'s `ast_to_blocks` is a macro, so the first source-code read in a fresh
session fails and the second succeeds. `LOAD sitting_duck` once, or call twice. Eagerly
loading it whenever panduck loads would fix this at the cost of pulling tree-sitter into
every `.rtf` read.
