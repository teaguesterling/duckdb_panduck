#pragma once

#include "duckdb.hpp"

#include <string>

namespace duckdb {

//! Format FAMILIES: one name in the format parameter that reaches a sibling
//! extension which reads something that is not a document.
//!
//!     format := 'ast:python'             -> sitting_duck  (language := 'python')
//!     format := 'log:cargo_build'        -> duck_hunt     (2nd positional)
//!     format := 'transcript:claude-code' -> quackie_stack (runtime := ...)
//!
//! THE GRAMMAR. format := name | family ':' sub | family. The value is split on
//! its FIRST ':' only, because duck_hunt's own values hold ':' (regexp:<pat>,
//! config:<path>), and log:regexp:^ERR must reach duck_hunt as regexp:^ERR. A bare
//! family means "sub-format auto". No reader-registry format name contains ':',
//! so the grammar changes the meaning of no existing value; 'code' keeps its own
//! route (the sitting_duck fallback) and is NOT a family.
//!
//! THE SUB IS THE EXTENSION'S OWN NAME. panduck keeps no alias table and no copy
//! of the extensions' value lists, so the names cannot go stale here.
//!
//! WHY A SEPARATE TABLE, NOT ROWS IN panduck_reader_registry(). That registry is
//! keyed by a file suffix or a URL scheme, and its tests hold every key to those
//! two shapes. A family is neither: it is chosen by name, never by path.
namespace readers {

struct FormatFamily {
	const char *family;     //!< 'ast', 'log', 'transcript'; also its policy name
	const char *reader_ext; //!< the DuckDB extension that reads it
	const char *function;   //!< the function dispatch calls
	const char *sub_param;  //!< how the sub reaches it: a named parameter, or 'format' (2nd positional)
};

//! The family part of a format value, lower-cased, or "" when the value names no
//! family. Throws InvalidInputException for 'x:...' with an unknown family x.
std::string FormatFamilyOf(const std::string &format);

//! The value with the family part lower-cased and the sub untouched. Other values
//! are returned lower-cased, as before.
std::string NormalizeFormatValue(const std::string &format);

} // namespace readers

void RegisterReaderFamilies(ExtensionLoader &loader);

} // namespace duckdb
