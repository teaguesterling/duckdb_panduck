# panduck

Native, in-process document IO for DuckDB.

`panduck` reads rich document formats directly into the unified
[`duck_block`](https://github.com/teaguesterling/duckdb_duck_block_utils) AST — no external
binary on `$PATH`, no subprocess per file — and dispatches any path to the right reader
from a registry that derives itself rather than being maintained by hand.

```sql
LOAD panduck;

SELECT * FROM read_panduck_doc('report.docx');   -- any document -> duck_blocks
SELECT * FROM read_panduck_doc('docs/*.md', filename := true);  -- a whole corpus
SELECT * FROM read_panduck_table('data.parquet'); -- any data file -> rows
SELECT * FROM doc_toc('report.docx');             -- table of contents, by path
SELECT * FROM doc_toc('docs/*.md', filename := true);  -- ...of many files; also doc_section and doc_search_sections
SELECT * FROM doc_section('report.docx', 'Methods');  -- one section, as duck_blocks
SELECT * FROM doc_section('report.docx', 'Meth', match := 'contains');  -- ...by fragment
SELECT * FROM doc_section('report.docx', 'Meth*ds', match := 'glob');  -- ...by duckeye's glob
SELECT * FROM doc_search_sections('report.docx', 'p < 0.05');  -- section BY ITS CONTENT
SELECT * FROM doc_section_blocks((SELECT blocks FROM d), 'Methods');  -- ...of a blocks list
SELECT * FROM doc_links('docs/*.md');             -- every link, with its file; also doc_images, doc_code_blocks
SELECT * FROM doc_metadata('docs/*.md');          -- every key (title, author, ...), with its file
SELECT * FROM doc_stats('docs/*.md');             -- one row per file: block, heading, link, word counts
SELECT * FROM doc_sections('docs/*.md');          -- one row per heading: id, path, level, span; content := true adds its text
SELECT * FROM doc_reader('page.html');            -- reading mode: drop nav, aside, page chrome

-- A notebook's markdown cells are held raw, so it has no headings by default.
-- expand_embedded parses them, and makes the notebook navigable.
-- Needs the markdown extension; without it this errors rather than returning 0 headings.
SELECT * FROM doc_toc('analysis.ipynb', expand_embedded := true);

-- expand_embedded also turns a ```csv, ```tsv, ```json or ```jsonl code block into a
-- native `table` block. A block that does not parse stays code, with the reason in
-- attributes['parse_error']; the source text is kept in attributes['source_text'].
SELECT * FROM read_panduck_doc('notes.md', expand_embedded := true);
-- The same conversion on its own, with no other extension needed:
SELECT panduck_blocks_parse_embedded(list(b)) FROM read_docx_blocks('report.docx') b;
SELECT panduck_embedded_to_table(E'a,b\n1,2', 'csv');   -- STRUCT(content, error)
```

**PDF needs one more extension.** `read_pdf_blocks` is panduck's; it delegates to
`read_pdf(..., grain := 'element')` on the consolidated PDF API and to
`read_pdf_elements(...)` on older releases. Both are provided by the
[`pdf`](https://duckdb.org/community_extensions/extensions/pdf) community extension:

The loaded catalog selects the API before the reader is bound. Page bounds,
whole-document heading levels and dense block ordering remain the same.

```sql
INSTALL pdf FROM community; LOAD pdf;   -- once; panduck does not bundle it
LOAD panduck;

SELECT * FROM read_pdf_blocks('report.pdf', pages := '2-5');  -- PDF, by page
```

Without it you get a catalog error naming a function you never typed:

```
Catalog Error: Table Function with name read_pdf_elements does not exist!
Did you mean "read_pdf_blocks"?
```

That is the `pdf` extension being absent, not a problem with your file or your panduck
install.

**To see every optional dependency and whether you have it, ask panduck:**

```sql
SELECT * FROM panduck_dependencies();
--  extension         required_for          installed  loaded
--  pdf               pdf                   false      false
--  webbed            html                  true       true
--  duck_block_utils  doc_render, doc_sections, doc_toc   true       false
--  ...
```

It is derived from the same registry rows dispatch uses, so it cannot drift from what
panduck actually requires. Formats panduck reads itself — RTF, DOCX, ODT, EPUB, LaTeX, Org,
RST, ipynb, MediaWiki, Textile — need nothing beyond panduck and do not appear.

**Status:** ten native readers (RTF, DOCX, ODT, EPUB, LaTeX, Org, RST, ipynb, MediaWiki,
Textile), a Pandoc AST reader that reaches **every format pandoc can read**, document
metadata across all of them, a write direction that emits pandoc-compatible JSON, full
path dispatch, and a differential validator that checks panduck against real pandoc on
every run. The registry's `planned` list is empty — and it still knows the difference, so
nothing can route to a reader that doesn't exist.

## Why not just call pandoc?

Because pandoc is a Haskell program and there is no practical way to call it in-process:

- **[ShabbyX/libpandoc](https://github.com/ShabbyX/libpandoc)**, the only real C bindings,
  has been unmaintained since **2017** and targets pandoc 1.x. Pandoc is now 3.x.
- **Upstream has never shipped a C shared library.**
  [jgm/pandoc#6611](https://github.com/jgm/pandoc/issues/6611) has been open since 2020.
- Even if one existed, linking the **GHC runtime** into a `dlopen`'d extension inside
  DuckDB's already-multithreaded process would be a bad neighbour — and the ~200 MB moves
  from `$PATH` into the extension binary, which then can't ship as a community extension.

That leaves a CLI subprocess (~50–200 ms of fork/exec per file, no vectorization, no
pushdown) or an HTTP server. panduck does neither.

**panduck is compatible with pandoc's data model, not its ABI** — and that claim is
[tested, not asserted](docs/validation.md).

## Reading documents

| Function | Shape | Returns |
|---|---|---|
| `read_panduck_doc(src, format := 'auto', pages := '', filename := false, attributes := 'default', reader_params := MAP {})` | table | `duck_block` rows |
| `panduck_read_blocks(src, …)` | scalar | `LIST(duck_block)` |
| `read_panduck_table(src)` | table | rows and columns |
| `read_rtf_blocks(path)`, `read_org_blocks(path)`, … | table | one format, directly |
| `read_pandoc_blocks(path)` | table | a Pandoc JSON AST |

Two surfaces, mirroring [duckeye](https://github.com/teaguesterling/duckeye)'s own split:
a document is prose and becomes blocks; `--raw` is *"read FILE as data, not prose"* and
becomes a table. A `.csv` has no document structure and a `.docx` has no rows — one
function doing both would have to lie about one of them.

`read_panduck_doc` is a **table function**, so a filter pushes down to the reader. The
scalar `LIST` form plants a blocking aggregate that no predicate can pass, which is fine
for a README and not for a 400-page EPUB. See [Dispatch](docs/dispatch.md).

### Naming a document's format

`panduck_sniff_format(name, mime, head)` answers which format a document is, from its
file name or URL, its MIME type and its first bytes. Each argument can be NULL. The
answer is NULL when none of them says, so a caller can fall back.

The order is: a strong MIME type, then the suffix, then the first bytes, then
`text/plain`. `text/plain` is weak, because servers put it on markdown and source files.
A suffix that names another format wins over it. Pass at least the first 8 KiB as `head`:
a docx names itself in the headers of its first zip members.

```sql
SELECT panduck_sniff_format('README.md', 'text/plain', NULL) AS md,
       panduck_sniff_format(NULL, NULL, content) AS docx
FROM read_blob('test/fixtures/constructs_docx_no_ext');
-- md: markdown, docx: docx

SELECT panduck_sniff_format('data.bin', 'text/csv', NULL) AS csv,
       panduck_sniff_format(NULL, NULL, '#!/usr/bin/env python3'::BLOB) AS py,
       panduck_sniff_format('x.unknown', NULL, NULL) AS nothing;
-- csv: csv, py: py, nothing: NULL
```

A document format is its `panduck_format_for` name, so it works as `format :=`. A table
format is its own name (`csv`, `json`, `parquet`), not `data`. Source code is its language
(`py`, `sh`, `rb`, `js`). A JSON head with a `pandoc-api-version` key is `pandoc`.

## Reading a corpus

`src` takes a plain path, a **glob**, or a `VARCHAR[]`. A list may mix formats — each path
dispatches through the registry independently, so one call reads a DOCX and an ODT into one
block stream:

```sql
SELECT * FROM read_panduck_doc('docs/*.md');
SELECT * FROM read_panduck_doc(['test/fixtures/constructs.docx',
                                'test/fixtures/constructs.odt']);
```

`filename := true` adds a trailing `filename` column with the path each block came from.
It is **off by default for every source form**, so panduck's default output stays the
canonical seven columns. `element_order` is per document; `ORDER BY filename,
element_order` is a global order.

> **The original reason for that default has expired; the default has not changed.** This
> paragraph used to say `duck_block_utils` "refuses an eight-field struct at the binder",
> citing the then-released **3f2a0f0** (spec 6.3, on the retired 6.x line). Measured
> 2026-09-13 against what the community repository actually serves — `6c1c2e5`, spec 1.2,
> installed into a clean `extension_directory` from a stock CLI so panduck's own statically
> linked copy could not answer instead:
>
> ```
> 8th field named 'filename'   accepted
> 8th field named 'src'        Binder Error
> 8th field named 'zzz'        Binder Error
> seven fields                 accepted
> six fields                   Binder Error
> ```
>
> So the fleet was taught `filename` specifically, and the binder no longer refuses it. The
> default stays `false` for a different and now-explicit reason: **changing the default
> column set is a breaking change for every consumer that selects `*`**, which is a decision
> to make deliberately rather than inherit from a constraint that has lapsed. Recorded
> rather than quietly rewritten, because a justification that has expired reads as though it
> were still load-bearing.
>
> Scope of the measurement: this is `duck_block_utils` only. Whether `markdown` and `webbed`
> accept an eighth field was not tested and is not claimed.

```sql
SELECT filename, count(*) AS headings
FROM read_panduck_doc('docs/*.md', filename := true)
WHERE element_type = 'heading'
GROUP BY 1 ORDER BY 1;
```

Core's `filename := 'custom_name'` rename form is **deliberately unsupported**: an eighth
field named anything but `filename` does not bind as a `duck_block`, so honouring it would
hand back rows no consumer accepts. That one is not a lapsed constraint — it is the `src`
and `zzz` rows measured above, and it is the reason the eighth field's *name* is the whole
of what the fleet was taught.

A glob matching nothing **raises**, as it does in core. `pages` is real for PDF and raises
for formats that have none. `attributes := 'all'` asks in panduck's own vocabulary and
`reader_params := MAP{…}` passes a sibling's parameter through verbatim — and both are
**refused by name**, never ignored, on the branches that cannot thread them. See
[The doc_ namespace](docs/doc_namespace.md).

## The doc_* namespace

`doc_*` takes a **path**; `db_*` (in `duck_block_utils`) takes blocks you already hold.

```sql
SELECT level, title FROM doc_toc('report.docx');
SELECT doc_render('report.docx', 'md');
```

These load `duck_block_utils` on demand, exactly as reading `.md` loads `duckdb_markdown`.
panduck's core never needs it. See [The doc_ namespace](docs/doc_namespace.md).

## Writing Pandoc JSON

Panduck reads documents no pandoc reader would give you the same shape for, then hands
them back in a form pandoc accepts.

| Function | Returns |
|---|---|
| `panduck_blocks_to_pandoc_json(blocks)` | the whole document as **JSON text pandoc accepts** |
| `panduck_blocks_to_pandoc_ast(blocks)` | `STRUCT("pandoc-api-version", meta, blocks)` |
| `panduck_blocks_to_pandoc_blocks(blocks)` | the blocks array alone, for splicing |
| `panduck_write_pandoc_ast(path, blocks)` | writes the JSON to a file, returns `BOOLEAN` |

**To pipe a document straight into pandoc, use `panduck_blocks_to_pandoc_json`** — one call,
no file, and what DuckDB prints is a document pandoc parses:

```console
$ duckdb -list -noheader \
    -s "LOAD duck_block_utils;" \
    -s "SELECT panduck_blocks_to_pandoc_json(panduck_read_blocks('report.docx'))" \
  | pandoc -f json -t markdown
```

```sql
-- Or write it to a file
SELECT panduck_write_pandoc_ast('doc.json',
    (SELECT list(b) FROM read_odt_blocks('doc.odt') b));
```

### The converter names that moved from duck_block_utils

duck_block_utils used to register the Pandoc converter under these names, and panduck
registers them now. Add `LOAD panduck`; the SQL does not change. Each is an alias of the
`panduck_` function beside it, which stays.

| Name | panduck equivalent |
|---|---|
| `pandoc_ast_to_blocks(json)` | `panduck_pandoc_ast_to_blocks` |
| `read_pandoc_ast(path)` | `panduck_pandoc_ast_to_blocks` over the file; reads through DuckDB's file system |
| `duck_blocks_to_pandoc_ast(blocks)` | `panduck_blocks_to_pandoc_ast`, with `meta` and `blocks` typed `JSON` |
| `duck_blocks_to_pandoc_blocks(blocks)` | `panduck_blocks_to_pandoc_blocks` |
| `write_pandoc_ast(path, blocks)` | `panduck_write_pandoc_ast` |
| `pandoc_ast(blocks, meta :=, api_version :=)` | table form, for `COPY ... (FORMAT JSON)` |
| `pandoc_inlines_to_db_inlines`, `pandoc_inlines_to_text`, `duck_blocks_inlines_to_pandoc` | the inline converters |

The output is panduck's, which differs from duck_block_utils' in seven places, all
measured on 2026-10-30 with both copies in separate processes. The first four come from 59
Pandoc ASTs (pandoc 3.1.3 over the fixtures under `test/`, plus the `*.pandoc.json`
fixtures). The two table items come from hand-built tables, because every table in those
ASTs came from pandoc and takes another path. The last item comes from the converter
round-trip sweep:

- a footnote keeps its body, as the note's children; duck_block_utils writes `[note]`
- a citation keeps its text (`[@knuth1984]`) in a `Cite`; duck_block_utils writes `[cite]`
- a code block's content loses its trailing newline
- a raw block inside a container stays a `RawBlock` with its format; duck_block_utils
  writes a `Div` classed `raw`
- a table that did not come from pandoc writes each cell as `Para`; duck_block_utils
  writes `Plain`
- in a table that did not come from pandoc, a row shorter than the others stays short,
  and the column count is the widest row's. duck_block_utils pads short rows to the
  header's count. pandoc 3.1.3 reads both.
- writing a bare `deflist` block (a superseded type) gives a `Div`, not a `Para`

panduck also keeps text that duck_block_utils' copy loses: a list item with formatted
text, a formatted figure caption, and the last paragraph of a container in a document
with metadata. A pandoc table inside a container keeps its alignment. `make
check-converter-wordloss` checks that a round trip loses no word.

Errors are the same, including the nesting limit of 128.

> **Do not reach for `to_json()` on the AST struct.** Its `meta` and `blocks` fields hold
> JSON in `VARCHAR`, so `to_json()` escapes them as strings while `pandoc-api-version`
> serialises as a real array — producing a document that looks right and that pandoc
> rejects. `panduck_blocks_to_pandoc_json` exists for this.
>
> It shipped in v0.4.1 as `panduck_pandoc_ast_json`, which reads as *ast-in* when the
> argument is blocks. That name still works and is deprecated; a consumer searching for a
> blocks-to-JSON route did not find it and hand-rolled the assembly instead (#37).

The governing rule is that panduck may be **more faithful than pandoc** — richer
attributes, better block types, metadata pandoc does not extract — so long as the mapping
back to *valid* pandoc JSON stays total. Diverge where the source justifies it, discard
nothing, and never emit JSON pandoc rejects. `make check-writeback` enforces the last
clause by feeding every fixture and a set of hand-built constructs to a real pandoc.

## Reading a table block back as data

`panduck_table_read(content)` turns a `table` block's content
(`{"headers": [...], "rows": [[...]]}`) back into a relation with typed columns. It moved
from duck_block_utils, where it was `duck_block_table_read`.

```sql
SET VARIABLE t = (SELECT content FROM blocks WHERE element_type = 'table' LIMIT 1);
SELECT * FROM panduck_table_read(getvariable('t'));
```

- **Types.** Each column takes the first type that every non-empty cell fits under a
  strict cast: `BIGINT`, `DOUBLE`, `DATE`, `TIMESTAMP`, `BOOLEAN` (only `true`/`false`),
  else `VARCHAR`. `007` stays `VARCHAR`.
- **Empty cells are NULL**, in every column.
- **Names.** An empty or duplicate header becomes `column_<n>`, 1-based.
- **Ragged rows.** A short row pads with NULL; a long row adds a column. Padding may add
  at most max(1,000,000, cells present) cells, else the bind fails.
- **The argument must be a constant** (a literal, `getvariable()`, a prepared
  parameter): the bind step reads it to decide the columns. A subquery is rejected.

`panduck_table_cells(content)` gives the text of every header and row cell of a table block,
one cell per line, so a word count reads the cells and not the JSON (`doc_stats` uses it).
`NULL` gives `NULL`, and content that is not a table (malformed text, other JSON) is returned
as it is. Nothing throws.

```sql
SELECT panduck_table_cells('{"headers":["a","b"],"rows":[["c d","e"]]}');
--  'a' || chr(10) || 'b' || chr(10) || 'c d' || chr(10) || 'e' || chr(10)
```

## Formats

| Format | Extensions | Status |
|---|---|---|
| `rtf` | `.rtf` | **implemented** — `read_rtf_blocks` |
| `docx` | `.docx` | **implemented** — `read_docx_blocks` |
| `odt` | `.odt` | **implemented** — `read_odt_blocks` |
| `epub` | `.epub` | **implemented** — `read_epub_blocks` |
| `latex` | `.tex` `.latex` | **implemented** — `read_latex_blocks` |
| `org` | `.org` | **implemented** — `read_org_blocks` |
| `rst` | `.rst` | **implemented** — `read_rst_blocks` |
| `ipynb` | `.ipynb` | **implemented** — `read_ipynb_blocks` |
| `pandoc` | *(none — by `format :=` only)* | **implemented** — `read_pandoc_blocks` |
| `mediawiki` | `.wiki` `.mediawiki` | **implemented** — `read_mediawiki_blocks` |
| `textile` | `.textile` | **implemented** — `read_textile_blocks` |
| `markdown` `html` `pdf` | `.md` `.html` `.pdf` | routed to `duckdb_markdown`, `duckdb_webbed`, `pdf` |
| `zim_article` | `zim://…` | one article, via `zim` + `webbed` |
| `zim` | `.zim` | refused — an archive is a corpus, not a document |
| `toml` `yaml` | `.toml` `.yaml` | read verbatim as a `metadata` block |
| `data` | `.csv` `.parquet` `.json` `.xlsx` … | `read_panduck_table` only |
| `code` | anything unclaimed | falls through to `sitting_duck` |

### Every format pandoc reads

`json` is pandoc's own AST, so `read_pandoc_blocks` makes all **43** of pandoc's input
formats reachable with no per-format code:

```sql
-- anything pandoc reads, for anyone who has pandoc
SELECT * FROM read_pandoc_blocks('doc.json');
SELECT * FROM read_panduck_doc('doc.json', format := 'pandoc');
```

This does **not** make pandoc a dependency: the ten native readers need no external
binary. It adds a path for people who already have pandoc and want the other thirty-five
formats. `.json` deliberately does **not** auto-route here — it is already a data format,
and dispatch cannot tell an AST from any other JSON by its suffix.

## Document metadata

Every reader whose format carries metadata emits it as `kind='value'` elements, appended
after the blocks, with the field name in `attributes['key']`:

```sql
SELECT attributes['key'], content
FROM read_epub_blocks('book.epub') WHERE kind = 'value';
```

**Keys are pandoc's namespace, not the source's** — `dc:creator` becomes `author`,
RTF's `{\*\generator}` becomes `generator`. Measured against pandoc rather than assumed.

DOCX and ODT go further than pandoc, which extracts nothing at all from either despite the
files plainly carrying `dcterms:created` and `meta:generator`. Those fields carry
`attributes['source_type']` with their original spelling, so a format-derived field stays
distinguishable from a pandoc-derived one. RST is the only format with no document metadata
at all: a `:Author:` field list is a definition list, which is also what pandoc makes of
it.

`panduck_supported_extensions()` is panduck's self-description; `panduck_reader_registry()`
is the derived dispatch table. Adding a reader means flipping one row from `planned` to
`implemented` — dispatch picks it up with no code change. See [Dispatch](docs/dispatch.md).

## Installing

```sql
INSTALL panduck FROM community;
LOAD panduck;
```

panduck is in the DuckDB community extension repository as of
[community-extensions#2604](https://github.com/duckdb/community-extensions/pull/2604)
(merged 2026-09-07). The registry builds and publishes after merge on its own schedule, so
if `INSTALL` reports the extension as unknown, the artifact has not been served yet — build
from source below in the meantime.

`doc_toc` additionally requires **duck_block_utils >= 3.0.0** (spec 1.2, the renumbered 6.6); every other
function is independent of it.

## Building

Dependencies come from vcpkg (`pugixml` for XML, `minizip-ng` with `zlib` for ZIP
containers; `vcpkg_ports/` pins minizip-ng to duckdb-excel's version). The
`duck_block` vocabulary is a vendored copy of `duck_block_utils`' published header at
`src/include/duck_block_vocabulary.hpp`. The submodules below are DuckDB itself and the
build tooling; the vocabulary is not one.

Because the C++ constants catch a renamed type but *not* a changed value — which compiles
clean and silently stops matching — the copy comes with a check:

```sh
make check-vocabulary   # compares against the latest duck_block_utils release by name and value
```

It skips cleanly when upstream is unreachable (`--strict` makes that a failure). See
[Architecture](docs/architecture.md) for why the vocabulary is copied rather than pinned.

```sh
git clone --recurse-submodules https://github.com/teaguesterling/duckdb_panduck.git
cd duckdb_panduck
export VCPKG_TOOLCHAIN_PATH=/path/to/vcpkg/scripts/buildsystems/vcpkg.cmake
make release
```

Targets DuckDB **v2.0.0**.

```sh
make test           # sqllogictests
make check          # every guard below, all of them, then fails if any failed
```

| Guard | Checks |
|---|---|
| `check-vocabulary` | the vendored `duck_block` header against the latest duck_block_utils release, by name and value, plus provenance |
| `check-conformance` | every fixture through every reader, against upstream's pure-SQL macros |
| `check-converter` | every block type through the export and render paths |
| `check-divergence` | panduck's copy of the Pandoc converter against upstream's |
| `check-writeback` | every fixture and construct written back out, through a real pandoc |
| `test_pandoc_alignment` | the AST mapping against a real pandoc |
| `test_roundtrip` | differential validation against a real pandoc, per fixture |

CI also runs a **formatting** gate and a **wasm** gate, neither of which `make check`
covers:

```sh
make format-check   # clang-format + cmake-format + black, the three CI runs
make format-fix     # apply them
```

`format-check` is the whole gate. Running `clang-format` alone reports clean while CI
fails on the other two — the C++ is only one of the three things it checks. See
[Validation](docs/validation.md) for the wasm gate and what each guard has caught.

`make check` runs **all** of them and fails at the end rather than stopping at the first —
a red run that skips the rest reads as an ordinary failure rather than as "and three things
went unverified".

## Documentation

The documentation is published at <https://duckdb-panduck.readthedocs.io/>.

- [Architecture](docs/architecture.md) — the layering, and why nothing depends upward
- [Readers](docs/readers.md) — every reader, and what real writers actually emit
- [Dispatch](docs/dispatch.md) — the derived registry and runtime reader registration
- [The doc_ namespace](docs/doc_namespace.md) — path-taking sugar over `db_*`
- [Validation](docs/validation.md) — how the pandoc-compatibility claim is tested
- [libpanduck](docs/libpanduck.md) — the DuckDB-free format engine: the seam, the module contract, and how to move a reader behind it
- [Roadmap](docs/roadmap.md) — what is left now that the `planned` list is empty

## Related

- [`duckdb_duck_block_utils`](https://github.com/teaguesterling/duckdb_duck_block_utils) — the vocabulary and helpers over it
- [`duckdb_markdown`](https://github.com/teaguesterling/duckdb_markdown) — CommonMark + GFM
- [`duckdb_webbed`](https://github.com/teaguesterling/duckdb_webbed) — XML and HTML
- [`sitting_duck`](https://github.com/teaguesterling/sitting_duck) — source code ASTs via tree-sitter

## License

MIT — see [LICENSE](LICENSE).
