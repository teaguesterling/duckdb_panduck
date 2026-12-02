#pragma once

#include "duckdb.hpp"

namespace duckdb {

//! Registers panduck_sniff_format(name, mime, head): which format a document is, from
//! its file name or URL, its MIME type and its first bytes. Any argument may be NULL.
//!
//! The order is: a strong MIME type, then the name's suffix, then the first bytes, then
//! text/plain. text/plain is weak because servers and file managers put it on markdown
//! and source files. NULL means "no answer", so a caller can fall back. It never raises.
//!
//! The suffix is answered by ReaderRegistry, so a format panduck dispatches to (or a user
//! registered) needs no edit here. This file holds only what the registry has no place
//! for: MIME types, magic bytes, and the few suffixes that no reader claims.
void RegisterReaderSniffFunction(ExtensionLoader &loader);

} // namespace duckdb
