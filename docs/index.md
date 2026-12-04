# panduck

Native, in-process document IO for DuckDB.

panduck reads rich document formats directly into the unified `duck_block` AST — no
external binary on `$PATH`, no subprocess per file — and dispatches any path to the right
reader from a registry that derives itself rather than being maintained by hand.

```sql
LOAD panduck;

SELECT * FROM read_panduck_doc('report.docx');    -- any document -> duck_blocks
SELECT * FROM read_panduck_table('data.parquet'); -- any data file -> rows
SELECT level, title FROM doc_toc('report.docx');  -- table of contents, by path
```

## Where to start

| | |
|---|---|
| [Architecture](architecture.md) | The layering, and why nothing depends upward |
| [Readers](readers.md) | All ten formats, the Pandoc AST reader, and what real writers actually emit |
| [Dispatch](dispatch.md) | The derived registry and runtime reader registration |
| [The doc_ namespace](doc_namespace.md) | Path-taking sugar over `db_*` |
| [ATTACH a document](attach.md) | A document as a read-only database of views |
| [Validation](validation.md) | How the pandoc-compatibility claim is tested |
| [libpanduck](libpanduck.md) | The DuckDB-free format engine: the seam, the module contract, and how to move a reader behind it |
| [Roadmap](roadmap.md) | What is left now that the `planned` list is empty |

## Status

Ten native readers — **RTF**, **DOCX**, **ODT**, **EPUB**, **LaTeX**, **Org**, **RST**,
**ipynb**, **MediaWiki** and **Textile** — plus a **Pandoc AST reader** that reaches every format pandoc
can read, a **write direction** back out to pandoc JSON, document metadata across all of
them, full path dispatch, runtime reader registration, and a differential validator that
checks panduck against a real pandoc on every run.

**The roadmap's `planned` list is now empty.** A regression test pinned "a planned format
must not be routable" against a concrete extension for the project's whole life — `.docx`,
then `.odt`, `.epub`, `.tex`, `.org`, `.rst`, `.wiki` — each promotion turning it red and
demanding the format be finished rather than the test patched. MediaWiki was the last, so
the test now states the invariant directly instead of naming an example.

## The function surface

**Reading**

| Function | Shape |
|---|---|
| `read_panduck_doc(src, format := 'auto', pages := '', filename := false, attributes := 'default', reader_params := MAP {})` | table of `duck_block` rows; `src` is a path, a glob or a `VARCHAR[]` |
| `read_panduck_table(src)` | table of rows and columns |
| `panduck_read_blocks(src, …)` | `LIST(duck_block)` |
| `read_rtf_blocks(path)` … `read_pandoc_blocks(path)` | one format, directly |
| `read_latex_blocks_string(src)` and the org, rst, ipynb, pandoc forms | the same reader over a string rather than a path |

**Writing** — back out to a pandoc AST

| Function | Returns |
|---|---|
| `panduck_blocks_to_pandoc_json(blocks)` | the whole document as JSON text pandoc accepts |
| `panduck_expand_embedded(blocks)` | parse embedded fragments (a notebook's markdown cells) into blocks |
| `panduck_blocks_to_pandoc_ast(blocks)` | `STRUCT(pandoc-api-version, meta, blocks)` |
| `panduck_blocks_to_pandoc_blocks(blocks)` | the blocks array alone, for splicing |
| `panduck_write_pandoc_ast(path, blocks)` | `BOOLEAN` |

duck_block_utils' converter names (`pandoc_ast_to_blocks`, `read_pandoc_ast`,
`duck_blocks_to_pandoc_ast` and the rest) are panduck's now. The README lists them and the
seven places their output changed.

panduck's readers are deliberately **more faithful than pandoc** in places. The rule that
keeps that from becoming incompatibility: diverge where the source justifies it, discard
nothing, but the mapping back to *valid* pandoc JSON stays total. `make check-writeback`
enforces it by feeding every fixture's output to a real pandoc.

**Documents by path**

| Function | Returns |
|---|---|
| `doc_toc(src, format := 'auto')` | `level, title, id, indent, element_order` |
| `doc_render(src, output_format, format := 'auto')` | `md`, `html` or `text` |

**Introspection**

| Function | Returns |
|---|---|
| `panduck_supported_extensions()` | panduck's self-description as a reader |
| `panduck_reader_registry()` | the derived dispatch table |
| `panduck_reader_families()` | the format families: `ast:`, `log:`, `transcript:` (see [Dispatch](dispatch.md#format-families)) |
| `panduck_format_for(path)` | format name, or NULL if unclaimed |
| `panduck_can_read(path)` | boolean |
| `panduck_supported_paths()` | every claimed extension |
| `panduck_pandoc_ast_map()` | the pandoc-types 1.23 vocabulary correspondence |
| `panduck_version()`, `panduck_pandoc_api_version()`, `panduck_duck_block_type()` | build facts |

**Registration**

| Function | Effect |
|---|---|
| `CALL panduck_register_doc_reader(ext, function, [exts], options := …)` | route extensions to your own block reader |
| `CALL panduck_register_table_reader(ext, function, [exts], options := …)` | route extensions to your own table reader |
| `panduck_ensure_extension(name)` | load an installed extension; false if absent |

## Installing

panduck is **in** the DuckDB community extension repository —
[community-extensions#2604](https://github.com/duckdb/community-extensions/pull/2604)
merged on 2026-09-07:

```sql
INSTALL panduck FROM community;
LOAD panduck;
```

**A merged registry PR is not the same as an installable artifact.** The registry builds
and publishes on its own schedule after merge, so `INSTALL` may report the extension as
unknown for a while. The only reliable check is to try it in a clean directory:

```sql
SET extension_directory='/tmp/probe';   -- empty dir, so a local build cannot mask the answer
INSTALL panduck FROM community;
LOAD panduck;
SELECT panduck_version();
```

If that fails, the artifact has not been served yet — build from source in the meantime, see
[Building](https://github.com/teaguesterling/duckdb_panduck#building) in the README.

### `doc_toc` needs duck_block_utils 3.0.0 or newer

`doc_toc` calls `duck_blocks_toc_structs`, which exists only at duck_block_utils spec 1.2
(the renumbered 6.6; it first appeared at 6.5 on the retired internal line).
Against an older build it raises rather than returning wrong rows. Check with:

```sql
LOAD duck_block_utils;
SELECT duck_block_spec_version();   -- needs 1.2 or later (the renumbered 6.6)
--                                     served since duck_block_utils v3.1.0
```

Every other panduck function is independent of it.
