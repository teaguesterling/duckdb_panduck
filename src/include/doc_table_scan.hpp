#pragma once

// The table scan behind ATTACH ... (TYPE panduck) and doc_tables / doc_table: which tables a
// document has, in which order, under which names, and the SQL that reads each. One scan
// serves every surface, so they cannot disagree about which table is table N (#215).

#include "duckdb.hpp"

namespace duckdb {
namespace panduck_tables {

enum class TableNames { SLUGS, NUMBERED, NAMED_ONLY, BOTH };

//! One table found at ATTACH: a real `table` block, or a csv/tsv/json/jsonl code block.
struct FoundTable {
	idx_t n = 0;            //!< 1-based row in `tables`, in document order
	string kind;            //!< 'table', 'csv', 'tsv', 'json' or 'jsonl'
	string content;         //!< the table JSON, or the embedded text
	string title;           //!< caption, else the nearest heading above; empty = none
	string heading_id;      //!< that heading's attributes['id'], if it had one
	vector<string> columns; //!< header cells, real tables only
	int64_t element_order = 0;
	int64_t rows = -1; //!< data rows in the table JSON, real tables only; -1 = NULL (#215)
	string id;         //!< the table block's own attributes['id']; empty = NULL (#215)
	string view;       //!< the view name; empty = no view (TABLE_NAMES 'named_only')
	string ref;        //!< doc_tables only: the doc_table(...) call for this row
};

//! Which embedded kinds the list holds (decision E): none, all, one kind, or a list of kinds.
struct EmbeddedKinds {
	vector<string> kinds; //!< lower-case members of csv, tsv, json, jsonl
	string ref_arg;       //!< the value as written in a ref ("'all'", "['json', 'csv']"); empty = the default
	bool Has(const string &kind) const;
};
//! Parses `embedded := ...` (VARCHAR or LIST(VARCHAR)); NULL is the default 'none'. `label` names
//! the argument in the error ("embedded" or "EMBEDDED"). An unknown kind is an error.
EmbeddedKinds ParseEmbedded(const Value &v, const string &label);

//! FORMAT's value, lower-cased and checked against the reader registry.
string ParseFormat(const string &raw);
//! A local path made absolute; a local scheme passed through; a network address refused.
string ResolveDocPath(ClientContext &context, string path);
//! `read_panduck_doc(<path>, format := <format>)`, for embedding in SQL.
string ReadDocSql(const string &path, const string &format);
//! `fn`(path, format := format), for a view that selects from a doc_* macro (doc_links, ...).
string DocFnSql(const string &fn, const string &path, const string &format);
//! One read of the blocks, on a fresh Connection to `instance`. Real tables and embedded
//! data in one sequence, in document order, numbered from 1.
vector<FoundTable> IdentifyTables(ClientContext &context, DatabaseInstance &instance, const string &path,
                                  const string &format, const EmbeddedKinds &embedded);
//! The SELECT that reads one table's rows.
string TableViewSql(const FoundTable &t);
//! Names every table per `mode`, sets each table's `view`, returns the (view name, SQL) pairs.
vector<std::pair<string, string>> NameTables(vector<FoundTable> &tables, TableNames mode);
//! The `tables` listing, as literal data. `with_ref` adds the ref column (doc_tables).
string TablesListingSql(const vector<FoundTable> &tables, bool with_ref = false);

} // namespace panduck_tables
} // namespace duckdb
