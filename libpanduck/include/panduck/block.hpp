#pragma once

#include <map>
#include <string>
#include <utility>

// THE ENGINE'S CURRENCY: one duck_block row, with no DuckDB in it.
//
// Every reader panduck maintains produces the same seven-column duck_block row,
// and until now every reader declared its OWN private copy of that struct
// (IpynbRow, RstRow, ...) inside its DuckDB-facing half. Eleven copies of one
// vocabulary type, none of them reachable by a non-DuckDB consumer. This is the
// single shared declaration they collapse into (issue #104, milestone L1).
//
// Formats panduck does NOT maintain -- pdf and toml today -- are reached through
// adapters at the edge rather than by widening this type. The vocabulary is the
// contract; an adapter's job is to meet it.

namespace panduck {

//! A value that may be absent, distinctly from being empty.
//!
//! WHY THIS EXISTS AT ALL, since it reads like a reinvented std::optional: the
//! engine compiles at C++11 (libpanduck/CMakeLists.txt), where std::optional is
//! not available. It is deliberately minimal -- absent-or-present and nothing
//! else -- because that is the whole distinction the vocabulary needs.
//!
//! AND WHY THE DISTINCTION MATTERS. Teague ruled on 2026-10-05 that `''` is a real
//! value and NULL means absent: an empty document is a Doc row plus a Text row
//! whose content is the empty string, and a code block whose body is empty has
//! content `''`. A list or a rule has no body at all, and its content is NULL.
//! The two must not be folded together on the way to SQL.
//!
//! The duck_block spec's 2026-09-01 line (docs/duck_blocks_spec.md, commit 9c22810)
//! says otherwise: consumers MUST treat NULL and `''` as one absence, and producers
//! SHOULD emit NULL. It named its own cost -- "an INTENTIONALLY empty value cannot
//! be distinguished from a container carrying no content". This engine follows the
//! 2026-10-05 ruling, not that line. A consumer that wants the looser test can
//! still write `coalesce(content, '') <> ''`.
//!
//! WHAT A READER DOES. A parser that keeps `content` as a plain std::string cannot
//! tell an empty body from none, so it also records WHERE the source wrote a value
//! (a `content_present` flag on its own block struct, set at that site) and the
//! flatten step emits `NullableString::Null()` only when the content is empty and
//! the flag is false. The DuckDB Scan then maps `is_null` alone. A reader that
//! has not been migrated still maps through HasContent(), which is `present AND
//! non-empty`: for it, absent and empty both read NULL. That is a gap, not a
//! rule. A reader whose source never writes an empty value, because it drops empty
//! blocks, has nothing to migrate and may keep HasContent().
//!
//! HasContent() IS still the spec's portable test, `coalesce(content, '') <> ''`,
//! with a name on it in one place. Use it where the question is "is there text",
//! not where the question is "was a value written".
//!
//! One question from all of this is not about `content` at all -- whether an empty
//! document should have a spine, now that TYPE_DOCUMENT (added upstream in v3.4.0,
//! now vendored) makes a level-0 root expressible:
//! https://github.com/teaguesterling/duckdb_duck_block_utils/issues/63
template <class T>
struct Nullable {
	T value;
	bool is_null = false;

	Nullable() = default;
	Nullable(T v) : value(std::move(v)), is_null(false) { // NOLINT: implicit on purpose
	}

	static Nullable<T> Null() {
		Nullable<T> n;
		n.is_null = true;
		return n;
	}

	//! True when this carries a value that is present AND non-empty. Named for
	//! what callers actually ask, so no site has to spell the two conditions and
	//! risk spelling them differently.
	bool HasContent() const {
		return !is_null && !value.empty();
	}
};

using NullableString = Nullable<std::string>;

//! One duck_block row. Field names and order match the vocabulary's seven
//! columns exactly -- kind, element_type, content, level, encoding, attributes,
//! element_order -- because a consumer reading SQL output and a consumer reading
//! this struct should not have to translate between them.
struct Block {
	std::string kind;
	std::string element_type;

	//! NULLABLE, and the only field that is. NULL means absent; `''` is a real,
	//! empty value (Teague, 2026-10-05). See the note on Nullable above.
	NullableString content;

	int32_t level = 0;
	std::string encoding;
	std::map<std::string, std::string> attributes;
	int32_t element_order = 0;
};

// MIGRATION STATE, so the next change to this is deliberate rather than a surprise.
//
// A reader's Scan writes content one of two ways:
//
//     row.content.is_null ? Value(LogicalType::VARCHAR) : Value(row.content.value)
//     row.content.HasContent() ? Value(row.content.value) : Value(LogicalType::VARCHAR)
//
// The first keeps `''` and NULL apart (the 2026-10-05 ruling). The second turns an
// empty string into SQL NULL. A reader is moved from the second to the first one at a
// time, each with a test that pins the difference (#107), and only where its source
// can write an empty value. Do not delete HasContent() while any Scan still uses it.

} // namespace panduck
