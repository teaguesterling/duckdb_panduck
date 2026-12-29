#include "reader_registry.hpp"
#include "panduck_duckdb_compat.hpp"

#include "supported_extensions.hpp"

// Catalog::GetEntry below needs the COMPLETE type, not the forward declaration.
// On DuckDB v1.5.5 this header arrived transitively and omitting it was
// invisible; on DuckDB-next it does not, and the call fails to compile with
// "incomplete type 'duckdb::Catalog' used in nested name specifier". Included
// explicitly rather than left to whichever header happens to pull it in -- that
// is the property that changed.
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/default/default_functions.hpp"
#include "duckdb/catalog/default/default_table_functions.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"

#include <algorithm>
#include <cctype>

namespace duckdb {
namespace readers {

namespace {

//! Lowercase, dot-prefixed. Accepts "rtf", ".rtf" or ".RTF" so a caller
//! registering a reader does not have to guess which spelling the registry
//! wants.
std::string NormalizeExt(const std::string &raw) {
	std::string s;
	for (char c : raw) {
		s.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
	}
	if (!s.empty() && s[0] != '.') {
		s.insert(s.begin(), '.');
	}
	return s;
}

} // namespace

//! Drop a `?query` or `#fragment` from an http(s) URI's basename. Either may come
//! first, so this cuts at whichever appears earliest.
static std::string StripUrlQuery(const std::string &base) {
	auto cut = base.find_first_of("?#");
	return cut == std::string::npos ? base : base.substr(0, cut);
}

//! Drop a git URI's `?ref=<rev>` query, which is the canonical place for its
//! revision (duck_tails#68). It is NOT StripUrlQuery: in a git URI the query
//! starts at the first `?ref=`, `#` is part of a file name, and a bare `?` is a
//! glob wildcard in the path (duck_tails docs/git_uris.md, "Query component
//! rules"). Nothing follows the ref, so the cut is safe on the whole path.
static std::string StripGitRefQuery(const std::string &path) {
	auto cut = path.find("?ref=");
	return cut == std::string::npos ? path : path.substr(0, cut);
}

//! Schemes whose URIs carry decoration AFTER the extension, with the rule that
//! removes it. A scheme absent here needs no cleaning -- see the measurement in
//! ExtOfPath.
struct SchemeCleaner {
	const char *scheme;
	std::string (*clean)(const std::string &);
	//! Clean the whole path BEFORE the basename is taken, not the basename. A git
	//! ref may carry `/` (`?ref=feature/foo`), so a basename taken first would be
	//! the tail of the ref. http(s) keeps its basename-only behaviour.
	bool whole_path;
};
static const SchemeCleaner SCHEME_CLEANERS[] = {
    {"git://", StripGitRefQuery, true},
    {"http://", StripUrlQuery, false},
    {"https://", StripUrlQuery, false},
};

static bool IsGitUri(const std::string &path) {
	return path.rfind("git://", 0) == 0;
}

static std::string ExtOf(std::string path) {
	// A URL SCHEME IS AN EXTENSION FOR REGISTRY PURPOSES.
	// `zim://wiki.zim/A/Article` names ONE ARTICLE inside an archive, and its
	// trailing segment usually has no dot at all -- so extension lookup answers
	// NULL and the source falls through to `code`. Keying on the scheme makes the
	// registry answer honestly for a shape that is a document.
	//
	// It is a DIFFERENT format from `.zim`: the archive is a corpus with no
	// single-document reading and is refused, while an article is HTML and reads
	// like any other. One suffix and one scheme, two answers, which is why this
	// cannot be a single row.
	if (path.rfind("zim://", 0) == 0) {
		return "zim://";
	}
	const SchemeCleaner *scheme_cleaner = nullptr;
	for (auto &cleaner : SCHEME_CLEANERS) {
		// A scheme is case-insensitive (RFC 3986 3.1; panduck#223 F8): `HTTPS://` is `https://`.
		auto scheme_len = strlen(cleaner.scheme);
		if (path.size() >= scheme_len && StringUtil::CIEquals(path.c_str(), scheme_len, cleaner.scheme, scheme_len)) {
			scheme_cleaner = &cleaner;
			break;
		}
	}
	if (scheme_cleaner && scheme_cleaner->whole_path) {
		path = scheme_cleaner->clean(path);
	}
	// AN HTTP(S) HOST IS NOT A FILE NAME (panduck#223 F1). `https://wikipedia.org` has no
	// basename, but the last-dot rule below read the host's `.org` as a suffix. The suffix
	// comes from the path after the host only; a URL with no path has none.
	if (scheme_cleaner && !scheme_cleaner->whole_path) {
		auto host_start = std::string(scheme_cleaner->scheme).size();
		auto path_start = path.find_first_of("/?#", host_start);
		if (path_start == std::string::npos || path[path_start] != '/') {
			return "";
		}
		path = path.substr(path_start);
	}
	auto slash = path.find_last_of("/\\");
	auto base = slash == std::string::npos ? path : path.substr(slash + 1);

	// A TRANSPORT SCHEME CARRIES DECORATION AFTER THE EXTENSION, and the extension
	// is what the registry keys on. `zim://` above is a different kind of scheme --
	// it NAMES the format, so it answers before any of this. These ones are
	// plumbing: the inner path decides the format, and they already worked whenever
	// the basename happened to END at the extension. Measured before changing
	// anything:
	//
	//     git://Doc.md                  markdown    already fine
	//     git://Doc.md@12345            NULL        the @rev
	//     https://x.org/doc.docx        docx        already fine
	//     https://x.org/doc.docx?v=1    NULL        the query
	//     https://x.org/doc.docx#frag   NULL        the fragment
	//     s3://b/doc.odt                odt         needs nothing, so gets nothing
	//
	// So the bug was never "schemes are unhandled" -- it was that nothing removed
	// what follows the extension. Hence a table of schemes that carry decoration
	// rather than a table of every scheme: s3:// and the rest are absent because
	// measurement says they need no entry, and an entry nothing needs is a claim
	// nothing checks.
	//
	// WHY THIS IS PER SCHEME AND NOT ONE BLANKET RULE: `?` and `#` are legal in a
	// local filename, so cutting at them everywhere would turn `notes?v1.md` into
	// `notes` and lose the extension.
	//
	// A git:// `@rev` IS NOT CUT HERE AT ALL. Where the revision ends is duck_tails'
	// grammar, read through the VFS -- see ExtOfPath(ClientContext &, ...). panduck's
	// own copy of it, StripGitRevision, cut at the last `@` and so broke
	// `a.md@HEAD@{0}` (#147); it was deleted once duck_tails shipped the
	// CanonicalizePath override (#148, stage 2).
	if (scheme_cleaner && !scheme_cleaner->whole_path) {
		base = scheme_cleaner->clean(base);
	}

	auto dot = base.find_last_of('.');
	if (dot == std::string::npos || dot + 1 >= base.size()) {
		return "";
	}
	return NormalizeExt(base.substr(dot));
}

//! The extension of a path, normalized. Pure string work -- no I/O, so
//! panduck_can_read() answers for a file that does not exist.
std::string ExtOfPath(const std::string &path) {
	return ExtOf(path);
}

//! A GIT URI'S REVISION IS duck_tails' GRAMMAR, NOT OURS, so it is read through
//! the VFS: duck_tails' CanonicalizePath moves `@rev` into `?ref=` (duck_tails#68),
//! and the `?ref=` cut then leaves the path. Only git:// pays for the call. Any other
//! path keeps the pure string answer and its no-I/O promise.
//!
//! THE RESULT IS KEPT ONLY IF IT MOVED A REVISION INTO `?ref=`, which is the one
//! thing the override does. Without the override, what comes back depends on the
//! DuckDB line, and none of it is canonical. On v1.5.6 the local filesystem
//! answers about `/<cwd>/git:/a.md@HEAD`, and the base FileSystem rule answers
//! `git:/a.md@HEAD`. On v2.0 (d54cbbe) it answers `git://a.md@HEAD/`, measured: a
//! git:// URI with a trailing `/`, so its basename is empty. A scheme check passed
//! that and lost the `@rev` fallback; reader_registry.test failed on v2.0 for it.
//! Anything else is read as written, which also covers an override that had
//! nothing to move. The catch is for a registered prefix whose filesystem refuses
//! the path.
//!
//! The answer only chooses the reader. The reader opens the path as written.
std::string ExtOfPath(ClientContext &context, const std::string &path) {
	if (IsGitUri(path)) {
		try {
			auto canonical = FileSystem::GetFileSystem(context).CanonicalizePath(path);
			if (path.find("?ref=") == std::string::npos && IsGitUri(canonical) &&
			    canonical.find("?ref=") != std::string::npos) {
				return ExtOf(canonical);
			}
		} catch (std::exception &) {
		}
	}
	return ExtOfPath(path);
}

//! A reader parameter name must be a bare identifier.
//!
//! CHECKED AT REGISTRATION, not at render time, so a malformed row cannot be
//! STORED at all. The difference matters because a registry entry is
//! process-wide and permanent: a row accepted now would be rendered into every
//! later read_panduck_doc in the process, and the caller who then hits the
//! error has no way to tell which registration is responsible. Refusing at the
//! point of registration puts the error where the mistake is.
bool IsIdentifier(const std::string &s) {
	if (s.empty() || (!std::isalpha(static_cast<unsigned char>(s[0])) && s[0] != '_')) {
		return false;
	}
	for (char c : s) {
		if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') {
			return false;
		}
	}
	return true;
}

//! POLICY SETTINGS. Defence in depth, not a privilege boundary.
//!
//! `function` is validated at registration and options render from structured
//! data, so a registration cannot inject SQL. These exist for the deployment
//! that does not want runtime registration AT ALL, or wants a particular reader
//! off -- an embedder exposing panduck to untrusted SQL, where "you already
//! need arbitrary SQL to reach it" is not the reassurance it is for a local
//! session.
//!
//! EVERY DEFAULT PRESERVES TODAY'S BEHAVIOUR: registration allowed, every
//! reader on. A security control whose default changed what documents read
//! would cost more than it buys.
constexpr const char *SETTING_ALLOW_REGISTRATION = "panduck_allow_registration";
constexpr const char *SETTING_ENABLED_READERS = "panduck_enabled_readers";
constexpr const char *SETTING_DISABLED_READERS = "panduck_disabled_readers";

//! Lowercase, trim, and split a comma list. ' ODT , rtf ' is what a person
//! types into a SET, and refusing it would make the setting hostile for no
//! gain.
std::vector<std::string> SplitPolicyList(const std::string &raw) {
	std::vector<std::string> out;
	std::string cur;
	auto flush = [&]() {
		size_t b = cur.find_first_not_of(" \t");
		size_t e = cur.find_last_not_of(" \t");
		if (b != std::string::npos) {
			out.push_back(cur.substr(b, e - b + 1));
		}
		cur.clear();
	};
	for (char c : raw) {
		if (c == ',') {
			flush();
		} else {
			cur += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		}
	}
	flush();
	return out;
}

std::string PolicySetting(ClientContext &context, const char *name) {
	Value v;
	if (!context.TryGetCurrentSetting(name, v) || v.IsNull()) {
		return "";
	}
	return v.ToString();
}

//! Is this FORMAT allowed to read? Allowlist first ('*' means all), denylist
//! after, so a format named in both is refused -- otherwise a reader could
//! smuggle itself back on.
//!
//! THE '*' CASE SKIPS PARSING THE ALLOWLIST AND NOTHING MORE: both settings are
//! still read and the denylist is still split on every call. Said plainly
//! because an earlier note claimed this "short-circuits before any list
//! parsing", which is half true -- and a half-true claim in a comment is what
//! this repo keeps paying for. The cost is per read (per path in the plural
//! builder), not per row, so it does not matter; the comment should still
//! describe the code.
bool ReaderFormatEnabled(ClientContext &context, const std::string &format) {
	auto lower = format;
	for (auto &c : lower) {
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}
	auto enabled = PolicySetting(context, SETTING_ENABLED_READERS);
	if (enabled != "*" && !enabled.empty()) {
		auto allow = SplitPolicyList(enabled);
		if (std::find(allow.begin(), allow.end(), lower) == allow.end()) {
			return false;
		}
	}
	auto denied = SplitPolicyList(PolicySetting(context, SETTING_DISABLED_READERS));
	return std::find(denied.begin(), denied.end(), lower) == denied.end();
}

//! SQL-visible form, so the dispatch macro can refuse BEFORE the code fallback
//! claims the source. A NULL format is not gated here -- dispatch has its own
//! name for that.
inline void ReaderEnabledFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = panduck::ClientContextOf(state);
	// WRITTEN WITH Vector::SetValue, for the reason RegistryFieldFun documents
	// below: UnaryExecutor's null protocol is NOT stable across DuckDB versions.
	// v1.5.5 has ExecuteWithNulls taking a (value, ValidityMask &, idx) lambda;
	// v2.0 REMOVED it in favour of a lambda returning optional<T>. This first
	// shipped as ExecuteWithNulls, which builds against the v1.5.5 pin and would
	// have broken the v2.0 canary -- a break the canary could not report, because
	// it only runs on push to main and dispatch, and CI had not started a job in
	// hours. SetValue has one spelling in both versions.
	//
	// A NULL format stays NULL rather than becoming false: it means "this source
	// has no name a policy could refuse it by" -- a reader registered with an
	// empty reader_ext -- and the gates read that as allowed. Turning it into
	// false would refuse every such reader under every policy, which is the
	// collateral kill panduck_policy_format exists to avoid.
	UnifiedVectorFormat input;
	args.data[0].ToUnifiedFormat(input);
	auto formats = UnifiedVectorFormat::GetData<string_t>(input);
	for (idx_t i = 0; i < args.size(); i++) {
		auto idx = input.sel->get_index(i);
		if (!input.validity.RowIsValid(idx)) {
			result.SetValue(i, Value());
			continue;
		}
		result.SetValue(i, Value::BOOLEAN(ReaderFormatEnabled(context, formats[idx].GetString())));
	}
}

//! Is `s` a function name safe to interpolate BARE into generated SQL?
//!
//! `function` names a table function to call, so it cannot be quoted the way a
//! VARCHAR argument is -- it has to be emitted as an identifier. That makes it
//! the one piece of registration data with no quoting to hide behind, and it
//! was validated nowhere: a registration could store `read_odt_blocks('x')
//! UNION ALL SELECT ...` and every later read of that extension would run it,
//! in a process shared with sessions that never registered anything.
//!
//! WHAT IS ALLOWED WAS SETTLED BY SURVEY, not by taste. Every `function` in the
//! builtin registry (12 of them), in every test, and in every documented
//! example is a PLAIN identifier -- read_odt_blocks, read_csv, st_read. No
//! schema-qualified example exists anywhere in the repo. One dot is permitted
//! as a deliberate superset, because my_schema.my_reader is a legitimate thing
//! to register and refusing it would be a new limitation rather than a fix.
//! Anything else -- parentheses, whitespace, a semicolon, a quote, an empty
//! string -- is refused.
bool IsQualifiedIdentifier(const std::string &s) {
	auto dot = s.find('.');
	if (dot == std::string::npos) {
		return IsIdentifier(s);
	}
	// Exactly one dot: schema.function. A second would be a catalog reference,
	// which no reader registers and which this deliberately does not try to
	// reason about.
	if (s.find('.', dot + 1) != std::string::npos) {
		return false;
	}
	return IsIdentifier(s.substr(0, dot)) && IsIdentifier(s.substr(dot + 1));
}

//! Does `arg` actually hold a value of `arg_type`?
//!
//! BOOLEAN AND INTEGER ARE RENDERED BARE -- unquoted -- so an unchecked `arg`
//! under either type is a direct SQL injection: arg_type 'BOOLEAN' with arg
//! "true) UNION SELECT ..." would be emitted verbatim into the reader call.
//! Only VARCHAR is quoted, and quoting is what makes it safe. So the bare types
//! are constrained to values that cannot be anything but a literal, and this
//! runs BOTH at registration (so the row cannot be stored) and again in the
//! renderer (so no future path can reach emission unchecked). The redundancy is
//! deliberate: this is the check the whole no-stored-fragment argument rests
//! on.
bool ArgMatchesType(const std::string &arg_type, const std::string &arg) {
	if (arg_type == "VARCHAR") {
		return true; // rendered quoted and escaped; any content is a literal
	}
	if (arg_type == "BOOLEAN") {
		return arg == "true" || arg == "false";
	}
	if (arg_type == "INTEGER") {
		if (arg.empty()) {
			return false;
		}
		size_t i = (arg[0] == '-' || arg[0] == '+') ? 1 : 0;
		if (i >= arg.size()) {
			return false;
		}
		for (; i < arg.size(); i++) {
			if (!std::isdigit(static_cast<unsigned char>(arg[i]))) {
				return false;
			}
		}
		return true;
	}
	return false;
}

ReaderRegistry &ReaderRegistry::Get() {
	static ReaderRegistry instance;
	return instance;
}

ReaderRegistry::ReaderRegistry() {
	struct Seed {
		const char *ext, *format, *reader_ext, *function, *kind;
	};
	// Claims for extensions that cannot describe themselves. panduck's OWN
	// formats are NOT here -- they are derived from
	// panduck_supported_extensions() below, so a reader landing in this extension
	// needs no edit to this table.
	static const Seed SEEDS[] = {
	    {".md", "markdown", "markdown", "read_markdown_blocks", KIND_DOC},
	    {".markdown", "markdown", "markdown", "read_markdown_blocks", KIND_DOC},
	    // webbed shipped read_html_blocks + parse_html_blocks in v2.8.1
	    // (2026-08-30), measured against community build 093856b. Until then it
	    // exposed only the SCALAR html_to_duck_blocks(html), which returns a LIST
	    // and so needed unpacking in a special-case branch of READ_DOC_MACRO.
	    // That branch is gone and these rows now name a function, so html takes
	    // the same generic path markdown does.
	    //
	    // This row was stale for five days and nothing noticed, which is the same
	    // two-clocks failure as the db_* -> duck_* rename: the registry is a
	    // COMPILE-TIME claim about a sibling's RUNTIME surface. check-vocabulary
	    // catches drift in the vendored constants and nothing catches drift here.
	    {".html", "html", "webbed", "read_html_blocks", KIND_DOC},
	    {".htm", "html", "webbed", "read_html_blocks", KIND_DOC},
	    {".pdf", "pdf", "pdf", "", KIND_DOC},
	    // A .zim is a CORPUS, not a document -- an archive of many articles,
	    // closer to a .zip than to a .docx. It is declared here so it stops
	    // FALLING THROUGH to `code` and being handed to sitting_duck as source: a
	    // binary archive parsed as a programming language is a silently wrong
	    // answer, which is worse than an honest refusal. Raised by duckeye, who
	    // routes .zim to duckdb_zim directly and needs panduck to answer honestly
	    // rather than plausibly.
	    {".zim", "zim", "zim", "", KIND_DOC},
	    // The SCHEME, not a suffix: one article, which is a document.
	    {"zim://", "zim_article", "zim", "", KIND_DOC},
	    {".json", "data", "json", "", KIND_TABLE},
	    // Config trees: a nested key-value document. Not prose, but not rows
	    // either.
	    {".toml", "toml", "toml", "", KIND_DOC},
	    {".yaml", "yaml", "yaml", "", KIND_DOC},
	    {".yml", "yaml", "yaml", "", KIND_DOC},
	    // .json is DATA, not a Pandoc AST. panduck used to route it to
	    // duck_block_utils' pandoc_ast_to_blocks, which made the IO engine depend
	    // on the helper layer -- the wrong direction. Anyone holding a Pandoc AST
	    // calls pandoc_ast_to_blocks(content) directly, which is the standalone
	    // usefulness duck_block_utils is meant to have. Reading Pandoc JSON
	    // natively belongs in panduck eventually; borrowing it does not.
	    //
	    // Genuinely tabular. Claimed so they do not fall through to the code
	    // fallback; read_panduck_doc refuses them by name and points at
	    // read_panduck_table.
	    {".csv", "data", "core", "", KIND_TABLE},
	    {".tsv", "data", "core", "", KIND_TABLE},
	    {".parquet", "data", "core", "", KIND_TABLE},
	    {".arrow", "data", "core", "", KIND_TABLE},
	    {".jsonl", "data", "core", "", KIND_TABLE},
	    {".ndjson", "data", "core", "", KIND_TABLE},
	    {".xlsx", "data", "excel", "", KIND_TABLE},
	};
	for (auto &s : SEEDS) {
		entries.push_back(ReaderEntry {s.ext, s.format, s.reader_ext, s.function, s.kind, SOURCE_BUILTIN});
	}
	// panduck's own implemented readers, DERIVED from its self-description rather
	// than restated. A 'planned' format has reader == nullptr and is skipped, so
	// dispatch can never route to a function that does not exist.
	for (size_t i = 0; i < FORMAT_COUNT; i++) {
		const auto &f = FORMATS[i];
		if (!f.reader || std::string(f.status) != std::string(STATUS_IMPLEMENTED)) {
			continue;
		}
		for (size_t j = 0; f.extensions[j] != nullptr; j++) {
			entries.push_back(
			    ReaderEntry {NormalizeExt(f.extensions[j]), f.format, "panduck", f.reader, KIND_DOC, SOURCE_BUILTIN});
		}
	}
	// THE ONE BUILTIN OPTION MAPPING: panduck's `attributes` intent onto webbed's
	// spelling.
	//
	// Held as DATA on the registry row rather than compiled into dispatch, so a
	// sibling renaming its parameter is a re-registration rather than a panduck
	// rebuild.
	//
	// '*' AND NOT 'classes'. webbed's grammar is
	// 'default' | 'classes' | '*' | true | false | ['id', ...], where 'default'
	// is
	// ['id','name','href','src'] and 'classes' is default PLUS 'class'. Only '*'
	// means every source attribute, which is what panduck's intent 'all' says.
	// Mapping 'all' to 'classes' would hand back five attributes to a caller who
	// asked for all of them -- silently, with no error -- and that is exactly
	// what panduck's own docs example did until webbed published the grammar and
	// it could be checked.
	//
	// There is no mapping for `attributes := 'default'`: that value is a sentinel
	// that renders to nothing without consulting the registry, so an unchanged
	// call generates byte-identical SQL to what it generated before options
	// existed.
	for (auto &e : entries) {
		if (e.format == "html" && e.function == "read_html_blocks") {
			e.options.push_back(ReaderOption {"attributes", "all", "capture_attributes", "*", "VARCHAR"});
		}
	}

	// FROZEN HERE, at the one moment every row is still builtin. Register() runs
	// only after construction, so nothing a user does can reach this map -- which
	// is the entire point: see BuiltinFormat's comment for the bypass it closes.
	for (auto &e : entries) {
		if (!e.format.empty()) {
			builtin_format[e.ext] = e.format;
		}
	}
}

std::string ReaderRegistry::BuiltinFormat(const std::string &ext) {
	auto it = builtin_format.find(ext);
	return it == builtin_format.end() ? std::string() : it->second;
}

std::vector<ReaderEntry> ReaderRegistry::Entries() {
	std::lock_guard<std::mutex> guard(lock);
	return entries;
}

bool ReaderRegistry::Lookup(const std::string &ext, ReaderEntry &out) {
	std::lock_guard<std::mutex> guard(lock);
	for (auto &e : entries) {
		if (e.ext == ext) {
			out = e;
			return true;
		}
	}
	return false;
}

void ReaderRegistry::Register(const ReaderEntry &entry) {
	std::lock_guard<std::mutex> guard(lock);
	// Replace, never append. "One reader per extension" holds BY CONSTRUCTION
	// rather than being asserted after the fact -- a user registration overrides,
	// it does not compete.
	for (auto &e : entries) {
		if (e.ext == entry.ext) {
			e = entry;
			return;
		}
	}
	entries.push_back(entry);
}

} // namespace readers

namespace {

using readers::ExtOfPath;
using readers::ReaderEntry;
using readers::ReaderRegistry;

// ------------------------------------------------------------------ scalar
// lookups
//
// These are C++ rather than SQL macros for one reason: a macro body that
// consults the registry is a subquery, and query() rejects subqueries in its
// argument -- which is exactly the expression dispatch has to build. See
// reader_registry.hpp.

enum class Field { FORMAT, FUNCTION, READER_EXT, KIND, EXT };

//! What panduck NATIVELY calls this source's extension -- from the map frozen
//! at registry construction, so a registration cannot change the answer. Empty
//! string becomes NULL, as for every other registry scalar, so callers can
//! coalesce past it.
//!
//! Deliberately NOT a Field of RegistryFieldFun: that reads the LIVE entry, and
//! reading the live entry is exactly the thing this exists to avoid.
void BuiltinFormatFun(DataChunk &args, ExpressionState &state, Vector &result) {
	UnifiedVectorFormat input;
	args.data[0].ToUnifiedFormat(input);
	auto paths = UnifiedVectorFormat::GetData<string_t>(input);
	for (idx_t i = 0; i < args.size(); i++) {
		auto idx = input.sel->get_index(i);
		if (!input.validity.RowIsValid(idx)) {
			result.SetValue(i, Value());
			continue;
		}
		auto fmt =
		    ReaderRegistry::Get().BuiltinFormat(ExtOfPath(panduck::ClientContextOf(state), paths[idx].GetString()));
		result.SetValue(i, fmt.empty() ? Value() : Value(fmt));
	}
}

template <Field F>
void RegistryFieldFun(DataChunk &args, ExpressionState &state, Vector &result) {
	// WRITTEN WITH Vector::SetValue RATHER THAN UnaryExecutor, because the
	// executor's null protocol is not stable across DuckDB versions: v1.5.5
	// offers ExecuteWithNulls with a (value, ValidityMask &, idx) lambda; v2.0
	// removed it in favour of a lambda returning optional<T>. SetValue has the
	// same signature in both, and a default-constructed Value IS the NULL -- so
	// one spelling covers both the value and the null case with no shim.
	//
	// This is a registry lookup over a handful of paths, not a hot loop, so the
	// cost of going through Value rather than the flat array does not matter
	// here. Reaching for the flat array WOULD need a shim, since v2.0 renamed the
	// mutable accessors.
	UnifiedVectorFormat input;
	args.data[0].ToUnifiedFormat(input);
	auto paths = UnifiedVectorFormat::GetData<string_t>(input);

	for (idx_t i = 0; i < args.size(); i++) {
		auto idx = input.sel->get_index(i);
		ReaderEntry entry;
		if (!input.validity.RowIsValid(idx) ||
		    !ReaderRegistry::Get().Lookup(ExtOfPath(panduck::ClientContextOf(state), paths[idx].GetString()), entry)) {
			result.SetValue(i, Value());
			continue;
		}
		const std::string *value = &entry.format;
		switch (F) {
		case Field::FUNCTION:
			value = &entry.function;
			break;
		case Field::READER_EXT:
			value = &entry.reader_ext;
			break;
		case Field::KIND:
			value = &entry.kind;
			break;
		case Field::EXT:
			value = &entry.ext;
			break;
		case Field::FORMAT:
			break;
		}
		result.SetValue(i, value->empty() ? Value() : Value(*value));
	}
}

//! The registry looked up by FORMAT NAME rather than by path: the first document
//! reader (kind 'doc', with a function) whose format is the argument. This is what
//! lets read_panduck_doc(src, format := 'docx') read a file whose extension does not
//! say docx -- a file the caller fetched under a temporary name. Empty maps to NULL,
//! as in RegistryFieldFun.
template <Field F>
void FormatFieldFun(DataChunk &args, ExpressionState &, Vector &result) {
	UnifiedVectorFormat input;
	args.data[0].ToUnifiedFormat(input);
	auto formats = UnifiedVectorFormat::GetData<string_t>(input);
	auto entries = ReaderRegistry::Get().Entries();
	for (idx_t i = 0; i < args.size(); i++) {
		auto idx = input.sel->get_index(i);
		Value out;
		if (input.validity.RowIsValid(idx)) {
			auto want = StringUtil::Lower(formats[idx].GetString());
			for (auto &e : entries) {
				if (e.format == want && e.kind == "doc" && !e.function.empty()) {
					auto &v = F == Field::READER_EXT ? e.reader_ext : e.function;
					out = v.empty() ? Value() : Value(v);
					break;
				}
			}
		}
		result.SetValue(i, out);
	}
}

void CanReadFun(DataChunk &args, ExpressionState &state, Vector &result) {
	UnaryExecutor::Execute<string_t, bool>(args.data[0], result, args.size(), [&](string_t path) {
		ReaderEntry entry;
		return ReaderRegistry::Get().Lookup(ExtOfPath(panduck::ClientContextOf(state), path.GetString()), entry);
	});
}

//! The sentinel meaning "the caller asked for nothing". Dispatch's
//! option-bearing named parameters default to it, and it renders to the empty
//! string WITHOUT consulting the registry -- which is what keeps a default read
//! byte-identical to the SQL panduck generated before options existed, for
//! every format, including the ones that map no options at all and would
//! otherwise raise.
static constexpr const char *OPTION_DEFAULT = "default";

//! panduck_reader_option_for(path, intent, value) -> "param := literal", or ''.
//!
//! THE RENDERING IS BY TYPE, and this is the whole security boundary. `param`
//! is re-checked as an identifier and `arg` re-checked against `arg_type` even
//! though registration already refused anything else: this function is the only
//! place registration data becomes SQL text, so it does not delegate its own
//! safety to a check that ran somewhere else. A VARCHAR goes through the same
//! doubling panduck_quote uses; BOOLEAN and INTEGER are emitted bare and are
//! therefore constrained to values that cannot be anything but a literal.
//! Nothing registrant-supplied reaches the generated SQL as SQL.
//!
//! AN UNMAPPED INTENT RAISES rather than being dropped. `pages` spent the life
//! of this macro being accepted and silently ignored, which is how it came to
//! read as a working feature at the call site; a reader that cannot honour
//! `attributes := 'all'` must say so rather than return a document quietly
//! missing what was asked for.
void ReaderOptionForFun(DataChunk &args, ExpressionState &state, Vector &result) {
	// SetValue rather than a TernaryExecutor, for the same version-neutrality
	// reason RegistryFieldFun gives: the executors' null protocol moved between
	// v1.5.5 and v2.0.
	UnifiedVectorFormat path_fmt, intent_fmt, value_fmt;
	args.data[0].ToUnifiedFormat(path_fmt);
	args.data[1].ToUnifiedFormat(intent_fmt);
	args.data[2].ToUnifiedFormat(value_fmt);
	auto paths = UnifiedVectorFormat::GetData<string_t>(path_fmt);
	auto intents = UnifiedVectorFormat::GetData<string_t>(intent_fmt);
	auto values = UnifiedVectorFormat::GetData<string_t>(value_fmt);

	for (idx_t i = 0; i < args.size(); i++) {
		auto v_idx = value_fmt.sel->get_index(i);
		// A NULL VALUE IS NOT THE SENTINEL, and conflating the two reopens the hole
		// the IS DISTINCT FROM guards in READ_DOC_MACRO close. Those guards only
		// cover the formats that map NO option; a format that DOES map one reaches
		// the generic branch and arrives here, so read_panduck_doc('x.htmltest',
		// attributes := NULL) would have rendered nothing and read the document
		// without the option -- accepted and ignored, by passing NULL instead of a
		// value, on exactly the formats where the option works.
		if (!value_fmt.validity.RowIsValid(v_idx)) {
			auto i_idx_err = intent_fmt.sel->get_index(i);
			auto named = intent_fmt.validity.RowIsValid(i_idx_err) ? intents[i_idx_err].GetString() : "an option";
			throw InvalidInputException("panduck: %s must name a value; NULL is not one", named);
		}
		if (values[v_idx].GetString() == OPTION_DEFAULT) {
			result.SetValue(i, Value(""));
			continue;
		}
		auto p_idx = path_fmt.sel->get_index(i);
		auto i_idx = intent_fmt.sel->get_index(i);
		if (!path_fmt.validity.RowIsValid(p_idx) || !intent_fmt.validity.RowIsValid(i_idx)) {
			result.SetValue(i, Value());
			continue;
		}
		auto path = paths[p_idx].GetString();
		auto intent = intents[i_idx].GetString();
		auto value = values[v_idx].GetString();

		ReaderEntry entry;
		ReaderRegistry::Get().Lookup(ExtOfPath(panduck::ClientContextOf(state), path), entry);
		const readers::ReaderOption *match = nullptr;
		for (auto &o : entry.options) {
			if (o.intent == intent && o.value == value) {
				match = &o;
				break;
			}
		}
		if (!match) {
			throw InvalidInputException("panduck: the reader for %s has no mapping for %s = '%s'", path, intent, value);
		}
		if (!readers::IsIdentifier(match->param) || !readers::ArgMatchesType(match->arg_type, match->arg)) {
			throw InvalidInputException("panduck: refusing to render option %s for %s", match->param, path);
		}
		std::string rendered = match->param + " := ";
		if (match->arg_type == "VARCHAR") {
			rendered += "'";
			for (char c : match->arg) {
				if (c == '\'') {
					rendered += "''";
				} else {
					rendered.push_back(c);
				}
			}
			rendered += "'";
		} else {
			rendered += match->arg;
		}
		result.SetValue(i, Value(rendered));
	}
}

//! panduck_render_params(MAP(VARCHAR, VARCHAR)) -> ", key := 'value'" per
//! entry, or ''.
//!
//! THE ESCAPE HATCH FOR THE VOCABULARY panduck_reader_option_for SERVES. That
//! path exists so panduck can ask a sibling for something ON ITS OWN BEHALF --
//! doc_render needs `class` for a faithful Pandoc Attr, and there is no caller
//! to ask. This is the complement: a caller who already knows a sibling's exact
//! parameter name (ignore_errors, say) says so directly, so panduck never grows
//! a vocabulary entry -- and a registry row -- for every option a sibling
//! happens to expose.
//!
//! SAME IDENTIFIER DISCIPLINE, ONE TYPE WIDE. `key` is checked with the same
//! IsIdentifier used at registration, so there is still no path from caller
//! input to a bare SQL fragment. `value` is always rendered as a quoted VARCHAR
//! literal, the same doubling panduck_quote uses -- there is no bare-typed arm
//! here the way panduck_reader_option_for has for BOOLEAN/INTEGER, because THAT
//! is precisely the arm measured to be a live injection under an unchecked
//! value ('true) UNION SELECT 1 --'). Restricting this surface to one type
//! removes the trap rather than re-litigating it: a caller wanting a boolean or
//! a list passes the literal text and the reader's own CAST does the rest.
void RenderParamsFun(DataChunk &args, ExpressionState &state, Vector &result) {
	UnifiedVectorFormat input;
	args.data[0].ToUnifiedFormat(input);

	for (idx_t i = 0; i < args.size(); i++) {
		auto idx = input.sel->get_index(i);
		if (!input.validity.RowIsValid(idx)) {
			// Reachable only if a caller strips the function's own null-propagation
			// (there is none registered here); READ_DOC_MACRO refuses reader_params
			// IS NULL before this function is ever reached, exactly as it does for
			// `filename` and `format`. Kept explicit rather than assumed unreachable.
			result.SetValue(i, Value());
			continue;
		}
		std::string rendered;
		// BOUND TO A NAMED LOCAL, NOT INLINED INTO THE LOOP HEAD.
		// MapValue::GetChildren returns a reference INTO the Value it is given;
		// GetValue(i) returns that Value by temporary, and a temporary bound to a
		// function PARAMETER (rather than directly to the range-for's own
		// reference) is destroyed at the end of the full expression -- before the
		// loop body ever runs. Inlined, this still compiled and ran, and MEASURED
		// (10 runs each): the empty map was clean every time, because a zero-entry
		// range never dereferences the dangling reference at all; a ONE-entry map
		// crashed every time (INTERNAL Error: Invalid PhysicalType for
		// GetTypeIdSize); a three-entry map failed every time too, but
		// inconsistently between that same internal error and a raw segfault
		// depending on what the freed memory had been overwritten with. So this was
		// never a two-or-more-entries bug -- any non-empty map was already broken,
		// reliably, and the smallest committed test (one entry) would have caught
		// it on its own. Keeping the Value alive in `map_val` for the loop's
		// duration is what the reference actually needs.
		Value map_val = args.data[0].GetValue(i);
		for (auto &entry : MapValue::GetChildren(map_val)) {
			auto &kv = StructValue::GetChildren(entry);
			auto key = kv[0].IsNull() ? std::string() : kv[0].GetValue<std::string>();
			if (!readers::IsIdentifier(key)) {
				throw InvalidInputException("panduck: reader_params key must be an identifier, got '%s'", key);
			}
			// A NULL VALUE IS NOT ONE, same ruling ReaderOptionForFun makes for an
			// option value: silently dropping the entry would be the parameter
			// accepted and ignored, and rendering the bare word NULL would emit `key
			// := NULL` -- syntactically a value, semantically not what MAP(VARCHAR,
			// VARCHAR) NULL means to a caller who never asked for that keyword at
			// all.
			if (kv[1].IsNull()) {
				throw InvalidInputException("panduck: reader_params['%s'] must name a value; NULL is not one", key);
			}
			rendered += ", " + key + " := '";
			for (char c : kv[1].GetValue<std::string>()) {
				if (c == '\'') {
					rendered += "''";
				} else {
					rendered.push_back(c);
				}
			}
			rendered += "'";
		}
		result.SetValue(i, Value(rendered));
	}
}

void EnsureExtensionFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = panduck::ClientContextOf(state);
	UnaryExecutor::Execute<string_t, bool>(args.data[0], result, args.size(), [&](string_t name) {
		return ExtensionHelper::TryAutoLoadExtension(context, name.GetString());
	});
}

//! panduck_function_exists(name) -- is a SCALAR function of this name in the
//! catalog now?
//!
//! ISSUE #27. doc_toc gated on duck_block_utils being PRESENT, which succeeds
//! for any installed version, then named duck_blocks_toc_structs -- a function
//! that exists only at spec 1.2 (6.5 on the retired line). A user on an older
//! build passed the gate and got
//!
//!     Catalog Error: Scalar Function with name duck_blocks_toc_structs does
//!     not exist! Did you mean "duck_blocks_toc"?
//!
//! which is issue #25's defect again: a function the caller never typed.
//!
//! WHY NOT ASK duck_block_spec_version() INSTEAD, which is the obvious
//! spelling. Because a SQL check written that way REFERENCES the sibling's
//! function, and a reference must BIND even on a branch that is not taken --
//! the whole CASE binds before any arm evaluates. So that version made the
//! ABSENT case throw a catalog error too, turning a narrow failure into a broad
//! one. Measured, and reverted.
//!
//! This asks the CATALOG rather than calling anything, so it binds when
//! duck_block_utils is absent, present-but-old, and current alike. It also asks
//! the question that actually matters -- does the function I am about to name
//! exist -- rather than inferring it from a version number, which is one
//! inference further from the failure.
void FunctionExistsFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = panduck::ClientContextOf(state);
	UnifiedVectorFormat input;
	args.data[0].ToUnifiedFormat(input);
	auto names = UnifiedVectorFormat::GetData<string_t>(input);
	for (idx_t i = 0; i < args.size(); i++) {
		auto idx = input.sel->get_index(i);
		if (!input.validity.RowIsValid(idx)) {
			result.SetValue(i, Value());
			continue;
		}
		// try/catch RATHER THAN OnEntryNotFound::RETURN_NULL. The overload that
		// returns an optional takes an EntryLookupInfo, and the templated form
		// needs scalar_function_catalog_entry.hpp -- whose static
		// ScalarFunctionCatalogEntry::Name is defined in the header and collides at
		// link time with DuckDB's own copy:
		//   multiple definition of `duckdb::ScalarFunctionCatalogEntry::Name'
		// Measured. The CatalogType overload needs no entry class and throws
		// instead, which costs one catch and no header.
		//! .c_str() IS LOAD-BEARING, NOT A TIDY-UP. It is what lets one spelling
		//! compile against both DuckDB majors:
		//!
		//!   v1.5.5  GetEntry(..., const string &catalog, const string &schema,
		//!   const string &name) v2.0    GetEntry(..., const Identifier &, const
		//!   Identifier &,   const Identifier &)
		//!
		//! Identifier's `const char *` constructor is IMPLICIT ("implicit
		//! conversion from literals is intentional"); its `const string &`
		//! constructor is EXPLICIT, because an Identifier carries case-insensitive
		//! semantics a bare string does not. So a runtime std::string binds in
		//! v1.5.5 and fails to bind in v2.0 --
		//!
		//!   error: no matching function for call to Catalog::GetEntry(
		//!       ClientContext&, CatalogType, const char [1], const char [5],
		//!       std::string)
		//!
		//! -- while a `const char *` binds in BOTH. INVALID_CATALOG and
		//! DEFAULT_SCHEMA are already string literals, which is why only the third
		//! argument broke.
		//!
		//! Found by the community registry's test_against_latest job, which builds
		//! every release PR against DuckDB v2.0. It only ran because the descriptor
		//! sets ref_next; without it that job prints "Skipping prerelease
		//! validation" and passes green having never looked. Same class as the
		//! compat shims in panduck_duckdb_compat.hpp, but no shim is needed here --
		//! one spelling satisfies both overload sets.
		//!
		//! THE QualifiedName FORM, since #102. v2.0.0 and DuckDB main both deprecate
		//! the three-Identifier overload ("Use GetEntry(context, catalog_type,
		//! QualifiedName) instead"), and its body only builds this same
		//! QualifiedName. The .c_str() note above still holds: QualifiedName takes
		//! three Identifiers, so the runtime name still needs the implicit
		//! `const char *` route. v1.5.6 has no static (CatalogType, QualifiedName)
		//! overload, so this line does not compile there. No panduck CI leg has
		//! built v1.5 since #161.
		const auto fn_name = names[idx].GetString();
		bool exists = true;
		try {
			Catalog::GetEntry(context, CatalogType::SCALAR_FUNCTION_ENTRY,
			                  QualifiedName(INVALID_CATALOG, DEFAULT_SCHEMA, fn_name.c_str()));
		} catch (std::exception &) {
			exists = false;
		}
		result.SetValue(i, Value::BOOLEAN(exists));
	}
}

// ------------------------------------------------------------------ registry
// table fn

struct RegistryBindData : public TableFunctionData {
	std::vector<ReaderEntry> rows;
};

struct RegistryGlobalState : public GlobalTableFunctionState {
	idx_t offset = 0;
	static unique_ptr<GlobalTableFunctionState> Init(ClientContext &, TableFunctionInitInput &) {
		return make_uniq<RegistryGlobalState>();
	}
};

unique_ptr<FunctionData> RegistryBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &return_types,
                                      panduck::BindNames &names) {
	names = {"ext", "format", "reader_ext", "function", "kind", "source"};
	return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR};
	auto result = make_uniq<RegistryBindData>();
	result->rows = ReaderRegistry::Get().Entries();
	return std::move(result);
}

void RegistryScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &data = input.bind_data->Cast<RegistryBindData>();
	auto &state = input.global_state->Cast<RegistryGlobalState>();
	idx_t count = 0;
	while (state.offset < data.rows.size() && count < STANDARD_VECTOR_SIZE) {
		const auto &e = data.rows[state.offset];
		output.data[0].SetValue(count, Value(e.ext));
		output.data[1].SetValue(count, Value(e.format));
		output.data[2].SetValue(count, Value(e.reader_ext));
		output.data[3].SetValue(count, e.function.empty() ? Value(LogicalType::VARCHAR) : Value(e.function));
		output.data[4].SetValue(count, Value(e.kind));
		output.data[5].SetValue(count, Value(e.source));
		state.offset++;
		count++;
	}
	output.SetCardinalityUnsafe(count);
}

// ------------------------------------------------------------------ CALL
// registration

struct RegisterBindData : public TableFunctionData {
	std::vector<std::string> exts;
	std::string reader_ext, function, kind;
	std::vector<readers::ReaderOption> options;
};

struct RegisterGlobalState : public GlobalTableFunctionState {
	bool done = false;
	static unique_ptr<GlobalTableFunctionState> Init(ClientContext &, TableFunctionInitInput &) {
		return make_uniq<RegisterGlobalState>();
	}
};

template <const char *KIND>
unique_ptr<FunctionData> RegisterBind(ClientContext &context, TableFunctionBindInput &input,
                                      vector<LogicalType> &return_types, panduck::BindNames &names) {
	names = {"ext", "reader_ext", "function", "kind"};
	return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR};
	auto result = make_uniq<RegisterBindData>();
	result->reader_ext = input.inputs[0].GetValue<string>();
	result->function = input.inputs[1].GetValue<string>();
	// POLICY FIRST, before any validation message: a deployment that has turned
	// registration off should hear that, not a critique of the name it passed.
	Value allow;
	if (context.TryGetCurrentSetting(readers::SETTING_ALLOW_REGISTRATION, allow) && !allow.IsNull() &&
	    !allow.GetValue<bool>()) {
		throw InvalidInputException("panduck: runtime reader registration is disabled (SET "
		                            "panduck_allow_registration = true to allow it)");
	}
	// VALIDATED IN THE BIND, like `options` below and for the same reason:
	// RegisterScan is the only writer and runs after this returns, so a throw
	// here leaves the registry untouched rather than storing a row and failing
	// later.
	if (!readers::IsQualifiedIdentifier(result->function)) {
		throw InvalidInputException("panduck: '%s' is not a valid function name; a reader function is "
		                            "interpolated directly into generated SQL, so it must be a plain or "
		                            "schema-qualified identifier",
		                            result->function);
	}
	result->kind = KIND;
	for (auto &v : ListValue::GetChildren(input.inputs[2])) {
		result->exts.push_back(v.GetValue<string>());
	}
	if (result->exts.empty()) {
		throw InvalidInputException("panduck: register requires at least one file extension");
	}

	// OPTIONS ARE VALIDATED HERE, IN THE BIND, so an ill-formed row never reaches
	// the registry. RegisterScan runs after this returns and is the only writer,
	// so a throw from here leaves the registry untouched -- which is the property
	// the test asserts by counting rows for the rejected extension afterwards,
	// not merely by catching an error. See ReaderOption for why the fields are
	// validated rather than trusted.
	auto opt_entry = input.named_parameters.find("options");
	if (opt_entry != input.named_parameters.end() && !opt_entry->second.IsNull()) {
		for (auto &row : ListValue::GetChildren(opt_entry->second)) {
			if (row.IsNull()) {
				throw InvalidInputException("panduck: options contains a NULL entry");
			}
			// READ BY NAME rather than by position. The named parameter's declared
			// STRUCT type fixes the order today, but a by-index read silently
			// mis-assigns every field if that declaration is ever reordered -- and
			// the field that would land in `param` decides what gets emitted as an
			// identifier.
			//
			// EVERY FIELD IS REQUIRED AND NULL IS NOT A VALUE. A field the caller
			// omits arrives here as NULL (the cast fills it in; it is not a bind
			// error), and folding NULL to "" made a row with no `arg` at all storable
			// under arg_type 'VARCHAR' -- it rendered `p := ''`, measured. The
			// design's claim is that a malformed row cannot be STORED, and a row
			// missing a field is malformed, so the NULL is refused here rather than
			// absorbed. An explicitly EMPTY `arg` is still accepted: `p := ''` is a
			// legitimate literal to want, and it is distinguishable from an absent
			// one.
			readers::ReaderOption o;
			auto &fields = StructValue::GetChildren(row);
			auto &field_types = StructType::GetChildTypes(row.type());
			for (idx_t i = 0; i < fields.size(); i++) {
				auto &name = field_types[i].first;
				if (fields[i].IsNull()) {
					// The cast is for v2.0, where the name is an Identifier and the
					// formatter SQL-quotes it: '"arg"', measured. Identity on v1.5.6.
					throw InvalidInputException("panduck: an option needs a non-NULL '%s'",
					                            static_cast<const string &>(name));
				}
				auto text = fields[i].GetValue<string>();
				if (name == "intent") {
					o.intent = std::move(text);
				} else if (name == "value") {
					o.value = std::move(text);
				} else if (name == "param") {
					o.param = std::move(text);
				} else if (name == "arg") {
					o.arg = std::move(text);
				} else if (name == "arg_type") {
					o.arg_type = std::move(text);
				}
			}
			if (!readers::IsIdentifier(o.param)) {
				throw InvalidInputException("panduck: param must be an identifier, got '%s'", o.param);
			}
			if (o.arg_type != "VARCHAR" && o.arg_type != "BOOLEAN" && o.arg_type != "INTEGER") {
				throw InvalidInputException("panduck: unknown arg_type '%s' (VARCHAR, BOOLEAN or INTEGER)", o.arg_type);
			}
			if (!readers::ArgMatchesType(o.arg_type, o.arg)) {
				throw InvalidInputException("panduck: arg '%s' is not a %s", o.arg, o.arg_type);
			}
			if (o.intent.empty()) {
				throw InvalidInputException("panduck: an option needs an intent");
			}
			result->options.push_back(std::move(o));
		}
	}
	return std::move(result);
}

void RegisterScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &data = input.bind_data->Cast<RegisterBindData>();
	auto &state = input.global_state->Cast<RegisterGlobalState>();
	if (state.done) {
		output.SetCardinalityUnsafe(0);
		return;
	}
	idx_t count = 0;
	for (auto &raw : data.exts) {
		ReaderEntry entry;
		entry.ext = readers::ExtOfPath("x" + (raw[0] == '.' ? raw : "." + raw));
		// A user reader's "format" is the extension that provides it, so
		// panduck_format_for names something a human can act on rather than a
		// generic "custom".
		entry.format = data.reader_ext;
		entry.reader_ext = data.reader_ext;
		entry.function = data.function;
		entry.kind = data.kind;
		entry.source = readers::SOURCE_USER;
		entry.options = data.options;
		ReaderRegistry::Get().Register(entry);

		output.data[0].SetValue(count, Value(entry.ext));
		output.data[1].SetValue(count, Value(entry.reader_ext));
		output.data[2].SetValue(count, Value(entry.function));
		output.data[3].SetValue(count, Value(entry.kind));
		count++;
	}
	state.done = true;
	output.SetCardinalityUnsafe(count);
}

// ------------------------------------------------------------------ SQL
// surface
//
// Dispatch is a SQL macro over query(), and its CASE is built entirely from C++
// scalars, so no subquery ever reaches query()'s argument. The generic branch
// -- "the registry names a function, so call it" -- covers builtin flat readers
// and user-registered readers with the same code path; only formats needing a
// bespoke shape are special-cased.

// ------------------------------------------------------------------ doc_*
// namespace
//
// doc_* takes a PATH; db_* takes blocks you already hold. That split is why
// this namespace belongs to panduck: taking a path is the IO engine's job, and
// it restores doc_toc('README.md') -- an ergonomic loss duck_block_utils
// recorded as an accepted cost when dispatch moved out.
//
// These load duck_block_utils on demand, exactly as reading .md loads markdown
// and .html loads webbed. panduck's CORE never needs it: every reader, the
// registry and both dispatchers work with duck_block_utils absent. Only this
// sugar depends on it, and it says so by name when it is missing.
//
// LIMITED TO WHAT IS ACTUALLY REACHABLE. duck_block_utils exposes two shapes:
//
//   C++ scalars, available at LOAD    duck_blocks_toc, duck_blocks_to_text ->
//   usable here macros behind PRAGMA duck_block_* duck_block_ansi and friends
//   -> NOT usable
//
// A macro created by a pragma cannot be reached from a panduck macro: it is
// invisible to the statement that loads the extension, and panduck cannot
// invoke a pragma from inside a macro. So doc_section and doc_sections_like are
// absent, and doc_render has no 'ansi' arm, until the pieces they need are
// reachable at LOAD.
//
// THE SPELLING HERE IS duck_*, NOT db_*, AND THAT CHANGED UNDER US.
// duck_block_utils renamed its whole surface (db_ reads as DATABASE everywhere
// else in SQL) and published it. Measured in an empty extension_directory, so
// the shared ~/.duckdb profile could not colour the result: community build
// 3f2a0f0 exports 0 db_* and 174 duck_*, with no back-compat aliases. These are
// RUNTIME name lookups against whatever build is installed, so they broke the
// moment that landed -- see doc_namespace.test, which is the alarm for exactly
// this and must be flipped in the same commit as these call sites.
//
// PARTLY UNBLOCKED, recorded as a measurement and not acted on: that same build
// registers duck_blocks_render_ansi and duck_block_section as C++ SCALARS at
// LOAD. Wiring doc_render 'ansi' or doc_section to them means checking their
// signatures against what those macros need, which is a separate change from
// this rename.

//! The one-document macro: what doc_toc was before `filename`. doc_toc (below) calls it, once for
//! the default call and once per file for filename := true. A macro cannot call itself, so the
//! many-file call needs this name.
const DefaultTableMacro DOC_TOC_ONE_MACRO = {DEFAULT_SCHEMA,
                                             "panduck_doc_toc_one",
                                             {"src", nullptr},
                                             {{"format", "'auto'"},
                                              // Threaded so a notebook is navigable. Without it doc_toc on an .ipynb
                                              // returns 0 rows -- the headings sit inside a raw markdown cell, which
                                              // is exactly what expansion discharges.
                                              {"expand_embedded", "false"},
                                              {nullptr, nullptr}},
                                             R"SQL(
SELECT * FROM query(
    -- GUARDED HERE, NOT INHERITED FROM read_panduck_doc, because this macro does not pass
    -- `format` along as a VALUE -- it renders it into SQL text through panduck_quote, which
    -- coalesces NULL to ''. So dispatch never saw a NULL to refuse: it saw the string '',
    -- resolved the format to '' and raised "resolves to format '' ... This is a panduck
    -- bug", blaming panduck for the caller's NULL. MEASURED. A misdiagnosis is worse than a
    -- silent default, because it sends the next person to read the wrong code.
    CASE WHEN format IS NULL
    THEN error('panduck: cannot use NULL as argument for "format"')
    -- SINGLE DOCUMENT ONLY. A table of contents over several documents is not a wider
    -- contents -- element_order restarts per document, so the column stops addressing
    -- anything and the entries interleave. Measured: '*.html' returned 7 merged rows.
    -- Tests what the source RESOLVES to rather than its shape, so a one-match glob and a
    -- one-element list still work; a LIST previously leaked
    -- `replace(VARCHAR[], ...)` out of panduck_quote, which named nothing useful.
    WHEN len(panduck_source_list(src)) > 1
    THEN error('panduck: doc_toc takes a single document; element_order restarts per '
               'document, so a glob or list interleaves them. Use '
               'read_panduck_doc(src, filename := true) for multiple documents')
    WHEN NOT panduck_ensure_extension('duck_block_utils')
    THEN error('panduck: doc_toc needs the duck_block_utils extension (INSTALL duck_block_utils FROM community)')
    -- PRESENCE IS NOT ENOUGH; THE VERSION IS THE REQUIREMENT (#27). ensure_extension succeeds
    -- for ANY installed duck_block_utils, and the body below names duck_blocks_toc_structs,
    -- which exists only at spec 1.2 (6.5 on the retired line). A user on an older build
    -- passed the gate and got
    --
    --     Catalog Error: Scalar Function with name duck_blocks_toc_structs does not exist!
    --     Did you mean "duck_blocks_toc"?
    --
    -- naming a function they never typed -- issue #25's defect again, one dependency over.
    --
    -- ASKED OF THE CATALOG, NOT OF duck_block_spec_version(). A SQL check spelled that way
    -- REFERENCES the sibling's function, and a reference BINDS even on a branch not taken,
    -- so it made the ABSENT case throw a catalog error too -- a narrow failure traded for a
    -- broad one. Measured and reverted before this. panduck_function_exists is panduck's
    -- own, binds always, and asks the question that actually matters: does the name I am
    -- about to emit exist?
    WHEN NOT panduck_function_exists('duck_blocks_toc_structs')
    THEN error('panduck: doc_toc needs duck_block_utils >= 3.0.0 (spec 1.2, or 6.5 on the retired line); the installed '
               'build has no duck_blocks_toc_structs. Run UPDATE EXTENSIONS, or see '
               'panduck_dependencies()')
    -- SWAPPED TO duck_blocks_toc_structs, the END STATE, not gated on the installed build.
    --
    -- duck_block_utils 6.5 reshaped duck_blocks_toc to return duck_block[] and moved this
    -- projection to duck_blocks_toc_structs. The five fields below exist on the _structs
    -- form and NOT on a duck_block, so against 6.5 the old name fails to bind:
    --
    --     Binder Error: Could not find key "title" in struct
    --
    -- A runtime gate on duck_block_spec_version() was built and verified on two real
    -- installs; it is preserved on branch spike/doc-toc-runtime-gate. It is NOT used here,
    -- by Teague's call: the registry maintainers review and merge in batches, so panduck's
    -- first publish and duck_block_utils 3.0.0 land together, and dispatch machinery would
    -- be guarding a window that never opens for anyone who installs after that.
    --
    -- THE CASE THAT LEAVES UNCOVERED, recorded rather than glossed: a user who already has
    -- duck_block_utils 2.0.0 and installs panduck without running UPDATE EXTENSIONS. That
    -- is not an intermediate state that closes on its own -- it persists until that user
    -- updates. Judged small enough not to carry permanent dispatch for on a first publish
    -- with no existing users. If it shows up in an issue, the gate branch is the fix.
    ELSE 'SELECT (t).level AS level, (t).title AS title, (t).id AS id, ' ||
         '(t).indent AS indent, (t).element_order AS element_order ' ||
         -- READS THROUGH read_panduck_doc RATHER THAN panduck_read_blocks when expanding.
         -- panduck_read_blocks is itself a SUBQUERY macro -- (SELECT list(b) FROM ...) -- and
         -- panduck_expand_embedded does its work in LAMBDAS, so substituting one into the
         -- other put a subquery inside a lambda:
         --     Binder Error: subqueries in lambda expressions are not supported
         -- Delegating reuses the expansion read_panduck_doc already performs, where list(b)
         -- aggregates a COLUMN and no subquery reaches a lambda. It also keeps the markdown
         -- gate in exactly one place instead of repeating it here.
         'FROM (SELECT unnest(duck_blocks_toc_structs((SELECT list(b ORDER BY b.element_order) ' ||
         'FROM read_panduck_doc(' || panduck_quote(panduck_source_list(src)[1]) ||
         ', format := ' || panduck_quote(format) ||
         ', expand_embedded := ' || CASE WHEN expand_embedded THEN 'true' ELSE 'false' END ||
         ') b))) AS t)'
    END
)
)SQL"};

const DefaultTableMacro DOC_TOC_MACRO = {
    DEFAULT_SCHEMA,
    "doc_toc",
    {"src", nullptr},
    {{"format", "'auto'"}, {"expand_embedded", "false"}, {"filename", "false"}, {nullptr, nullptr}},
    R"SQL(
SELECT * FROM query(
    CASE WHEN filename IS NULL
    THEN error('panduck: cannot use NULL as argument for "filename"')
    WHEN filename
    -- ONE READ OF ALL FILES, one call of the duck_block_utils function per file: see
    -- panduck_doc_toc_many. The guards are the ones of panduck_doc_toc_one, with the same text.
    THEN CASE WHEN list_bool_or(list_transform(panduck_source_list(src), lambda p: p IS NULL))
              THEN error('panduck: a multi-document source contains a NULL path')
              WHEN format IS NULL
              THEN error('panduck: cannot use NULL as argument for "format"')
              WHEN NOT panduck_ensure_extension('duck_block_utils')
              THEN error('panduck: doc_toc needs the duck_block_utils extension (INSTALL duck_block_utils FROM community)')
              WHEN NOT panduck_function_exists('duck_blocks_toc_structs')
              THEN error('panduck: doc_toc needs duck_block_utils >= 3.0.0 (spec 1.2, or 6.5 on the retired line); the installed '
                         'build has no duck_blocks_toc_structs. Run UPDATE EXTENSIONS, or see '
                         'panduck_dependencies()')
              ELSE 'SELECT * FROM panduck_doc_toc_many(' || panduck_src_lit(src) || ', ' || panduck_lit(format) ||
                   ', ' || panduck_bool_lit(expand_embedded) || ')'
         END
    ELSE 'SELECT * FROM panduck_doc_toc_one(' || panduck_src_lit(src) || ', format := ' || panduck_lit(format) ||
             ', expand_embedded := ' || panduck_bool_lit(expand_embedded) || ')'
    END
)
)SQL"};

//! The many-file call of doc_toc: ONE read of all files, then one call of the duck_block_utils function
//! per file through a GROUP BY, as doc_sections does. `filename` is first; rows are sorted by filename and
//! then by element_order, which is the order the function returns. A path listed twice is read once
//! (panduck_doc_once_sql). The blocks go in as a struct of the seven fields: the filename column is not one of them.
const DefaultTableMacro DOC_TOC_MANY_MACRO = {DEFAULT_SCHEMA,
                                              "panduck_doc_toc_many",
                                              {"srcs", "format", "expand_embedded", nullptr},
                                              {{nullptr, nullptr}},
                                              R"SQL(
SELECT filename, (t).level AS level, (t).title AS title, (t).id AS id, (t).indent AS indent,
       (t).element_order AS element_order
FROM (SELECT filename,
             unnest(duck_blocks_toc_structs(list(struct_pack(kind := kind, element_type := element_type,
                 content := content, level := level, encoding := encoding, attributes := attributes,
                 element_order := element_order) ORDER BY element_order))) AS t
      FROM query(panduck_doc_once_sql(srcs, format, expand_embedded))
      GROUP BY filename)
ORDER BY filename, (t).element_order
)SQL"};

// The macro TABLE is version-neutral -- see panduck::PanduckMacro. DuckDB's own
// DefaultMacro changed shape between v1.5.5 and v2.0, and the SQL below is the
// part worth keeping in one place; only the conversion is version-aware.
const panduck::PanduckMacro SCALAR_MACROS[] = {
    {DEFAULT_SCHEMA,
     "panduck_quote",
     {"s", nullptr},
     {{nullptr, nullptr}},
     "'''' || replace(coalesce(s, ''), '''', '''''') || ''''"},

    // Is this source string a PATTERN or a PATH? Only these three characters
    // make a glob in DuckDB's matcher. A plain path deliberately does NOT go
    // through the filesystem: a caller naming one file must keep today's
    // behaviour, including the reader's own error if it is missing, rather than
    // getting a glob-shaped error from panduck.
    // duckeye's -S/-s glob, as an ILIKE pattern (#163): `*` is any run, `?` is one
    // character, and `%`, `_` and `\` are literal. Taken from duckeye_like() so there is
    // ONE copy; duckeye also needs the translation outside doc_section (its zim paths and
    // its id compare), which is why it is a named function and not only a mode.
    //
    // THE ORDER OF THE REPLACEMENTS IS THE CONTRACT: backslash first, so the escapes added
    // after it are not doubled. The caller adds the '%' on each side and ESCAPE '\'.
    //
    // SQL, not C++ behind the libpanduck seam (Teague, 2026-11-10: "SQL now, C++ later").
    // The output is an ILIKE pattern, which means nothing outside SQL; a libpanduck
    // matcher for a consumer without SQL is #164.
    {DEFAULT_SCHEMA,
     "panduck_glob_like",
     {"pattern", nullptr},
     {{nullptr, nullptr}},
     "replace(replace(replace(replace(replace(pattern, '\\', '\\\\'), '%', '\\%'), '_', '\\_'), "
     "'*', '%'), '?', '_')"},

    {DEFAULT_SCHEMA,
     "panduck_is_glob",
     {"s", nullptr},
     {{nullptr, nullptr}},
     "contains(s, '*') OR contains(s, '?') OR contains(s, '[')"},

    // Every source form becomes one VARCHAR[] here, so nothing downstream has
    // to branch on which form the caller used. flatten() preserves argument
    // order for a list, which is what makes read_panduck_doc(['a','b'])
    // deterministic independent of the filesystem.
    //
    // NO LONGER NEUTRAL, reversing the original Task 2 ruling. The plan's first
    // cut said this primitive stays neutral and dispatch alone owns the
    // empty-match raise -- but dispatch only ever sees the FLATTENED list, and
    // flatten() throws away which element produced which paths.
    // read_panduck_doc(['a.odt', '*.nomatch']) flattens to just
    // ['a.odt'], and a length check on THAT tells dispatch "one path resolved",
    // which is true and useless: it can no longer see that the second element
    // matched nothing.  A caller silently loses a source that named itself in
    // the call.  So each glob is checked as it expands, here, before flatten()
    // erases the boundary between elements -- the only place in the pipeline
    // where that boundary still exists.  Dispatch's own len(...) = 0 check on
    // the whole list stays; it is now redundant for a list but still the one
    // that catches a BARE glob matching nothing.
    {DEFAULT_SCHEMA,
     "panduck_source_list",
     {"src", nullptr},
     {{nullptr, nullptr}},
     "CASE WHEN typeof(src) LIKE '%[]' "
     "     THEN flatten(list_transform(src::VARCHAR[], "
     "                  lambda p: CASE WHEN panduck_is_glob(p) "
     "                                 THEN CASE WHEN len(panduck_glob(p)) = 0 "
     "                                      THEN error('panduck: no files "
     "matched ' || p) "
     "                                      ELSE panduck_glob(p) END "
     "                                 ELSE [p] END)) "
     "     WHEN panduck_is_glob(src::VARCHAR) "
     "          THEN CASE WHEN len(panduck_glob(src::VARCHAR)) = 0 "
     "               THEN error('panduck: no files matched ' || src::VARCHAR) "
     "               ELSE panduck_glob(src::VARCHAR) END "
     "     ELSE [src::VARCHAR] END"},

    // The read_panduck_doc call that doc_links, doc_images and doc_code_blocks run: EACH FILE
    // IS READ ONCE. Those functions key their windows and joins on `filename`, so two copies
    // of one file (a path listed twice, or a glob and a path that overlap) interleaved their
    // rows. The list is expanded first and deduplicated after, and a list that comes down to
    // one file is passed as that file, so the single-file branches (yaml, toml, pdf) accept it.
    // Sorted, not first-seen: the functions order their output by filename anyway. Two
    // spellings of one file stay two sources, their `filename` values differ. read_panduck_doc
    // itself is not changed.
    {DEFAULT_SCHEMA,
     "panduck_doc_once_sql",
     {"src", "format", "expand_embedded", nullptr},
     {{nullptr, nullptr}},
     // The list is expanded ONCE: the one-element list [panduck_source_list(src)] is passed
     // to a lambda as `l`. A glob of 200 files cost 0.13 s more when it was expanded three
     // times. A NULL element is an error, as in read_panduck_doc: list_distinct would drop it.
     // An explicit `format` is refused for two or more different files: read_panduck_doc ignores it
     // there and reads each file by its extension, so the rows would change with the list length.
     // One file (also a path listed twice) keeps it. A NULL format is refused first, for one file and for
     // several, with the error that doc_toc, doc_section, doc_search_sections and doc_sections give: so all nine
     // functions answer a NULL format alike.
     "list_transform([panduck_source_list(src)], lambda l: "
     "  CASE WHEN format IS NULL "
     "       THEN error('panduck: cannot use NULL as argument for \"format\"') "
     "       WHEN list_bool_or(list_transform(l, lambda p: p IS NULL)) "
     "       THEN error('panduck: a multi-document source contains a NULL path') "
     "       WHEN len(list_distinct(l)) > 1 AND format IS NOT NULL AND format <> 'auto' "
     "       THEN error('panduck: format := ' || panduck_quote(format) || ' cannot be used with several files: each "
     "file in a "
     "many-file call is read by its extension. Make one call per file, or leave format out') "
     "       ELSE 'SELECT * FROM read_panduck_doc(' || "
     "         CASE WHEN len(list_distinct(l)) = 1 "
     "              THEN panduck_quote(list_distinct(l)[1]) "
     "              ELSE '[' || array_to_string(list_transform(list_sort(list_distinct(l)), "
     "                          lambda p: panduck_quote(p)), ', ') || ']' END || "
     "         ', format := ' || panduck_quote(format) || "
     "         ', filename := true, expand_embedded := ' || coalesce(expand_embedded::BOOLEAN, false)::VARCHAR || ')' "
     "  END)[1]"},

    // A VALUE AS SQL TEXT, KEEPING NULL. panduck_quote turns NULL into '', which would change what
    // a macro that passes the value on does with it. These three keep the NULL, so the one-document
    // macro sees what the caller wrote. A boolean is cast first: a text that is not one fails in
    // the cast, and nothing of it reaches the SQL.
    {DEFAULT_SCHEMA,
     "panduck_lit",
     {"x", nullptr},
     {{nullptr, nullptr}},
     "CASE WHEN x IS NULL THEN 'NULL::VARCHAR' ELSE panduck_quote(x) END"},
    {DEFAULT_SCHEMA,
     "panduck_bool_lit",
     {"x", nullptr},
     {{nullptr, nullptr}},
     "CASE WHEN x IS NULL THEN 'NULL::BOOLEAN' ELSE x::BOOLEAN::VARCHAR END"},
    // The source of a one-document call, as it resolves: one path as that path, else the list.
    {DEFAULT_SCHEMA,
     "panduck_src_lit",
     {"src", nullptr},
     {{nullptr, nullptr}},
     "CASE WHEN src IS NULL THEN 'NULL::VARCHAR' ELSE "
     "list_transform([panduck_source_list(src)], lambda l: "
     "  CASE WHEN len(l) = 1 THEN panduck_lit(l[1]) "
     "       ELSE '[' || array_to_string(list_transform(l, lambda p: panduck_lit(p)), ', ') || ']::VARCHAR[]' END)[1] "
     "END"},

    // Build the UNION ALL that dispatch runs. One arm per path, joined in list
    // order.
    //
    // PROVENANCE IS PROJECTED, NOT REQUESTED. `SELECT *, '<path>' AS filename`
    // puts the column AFTER the canonical seven by construction, because SELECT
    // * emits those first. That matters more than it looks: duck_block spec 6.4
    // keys 8-field acceptance on the exact type with filename LAST, every
    // consumer reads the struct by index, and BOTH shipped sibling producers
    // got this wrong by emitting the column first (webbed a865d37, markdown
    // 340c0cd) -- refused at the binder rather than misread, but refused. A
    // projection cannot make that mistake.
    //
    // It also means panduck needs nothing from a sibling to have provenance:
    // the path is already in hand at dispatch time.
    //
    // THREE DEFECTS FIXED HERE across two rounds of review, all because this
    // builder assumed every path behaves like the generic branch's plain flat
    // readers and none of those assumptions held.
    //
    // 1. NO EXTENSION GATE. panduck_ensure_extension does not merely produce a
    // nicer error -- it is TryAutoLoadExtension (reader_registry.cpp), so
    // skipping it meant a community reader (webbed's read_html_blocks, say)
    // that the single-path branch would have loaded automatically instead
    // surfaced a raw Catalog Error through a plural call. Each arm now wraps
    // its SELECT in an ensure-or-named-error CASE, so the two paths agree both
    // in behaviour and in wording.
    //
    // 2. SILENT DATA LOSS (round 1). panduck_reader_function_for(p) is NULL for
    // every registry entry whose `function` is deliberately empty -- pdf, toml,
    // yaml, zim, zim://, and every KIND_TABLE format (csv, json, ...), all
    // served by READ_DOC_MACRO's own special-cased branches rather than a plain
    // table function. Concatenating a NULL reader name nulled the whole arm,
    // and array_to_string SKIPS NULL elements -- so read_panduck_doc(['a.odt',
    // 'x.pdf']) silently returned only a.odt's rows, no error. Refusing loudly
    // is the correct behaviour for now; teaching this builder the special
    // branches is a separate change.
    //
    // 3. SILENT DATA LOSS AGAIN, THROUGH THE ROUND-1 FIX ITSELF (round 2).
    // `error(NULL) IS NULL` is true -- error() does not throw on a NULL
    // argument, it silently RETURNS NULL. The round-1 fix's own named-error
    // arm, `error('...' || panduck_reader_extension_for(p)
    // || '...')`, concatenates NULL whenever a reader is registered with an
    // empty reader_ext (panduck_register_doc_reader('', fn, exts) -- meaning
    // "no companion extension needed"), so panduck_reader_extension_for(p)
    // answers NULL, panduck_ensure_extension(NULL) answers NULL (not TRUE), and
    // the ELSE below used to build error(NULL) -- itself NULL, skipped by
    // array_to_string exactly like defect 2. Reproduced end to end: register
    // such a reader, put it in a list with an ODT, and the second document
    // silently vanishes with no error. FIXED by hoisting the NULL check into
    // the WHEN rather than the message: a NULL reader_ext takes the SAME path a
    // real extension that loaded fine would (nothing to ensure), so the ELSE is
    // only ever reached when reader_extension_for(p) is proven NON-NULL, and no
    // coalesce is needed there.
    //
    // A NULL PATH ELEMENT gets the same structural treatment, checked FIRST: a
    // caller can write read_panduck_doc(['a.odt', NULL]), and
    // panduck_reader_function_for(NULL) also answers NULL (not "no function for
    // this format" but "no input to look up at all"), which used to fall into
    // defect 2's own arm with p itself NULL -- naming a NULL path in the
    // message and nulling it right back out through the same error(NULL) trap.
    // Checked ahead of the function-lookup so every later arm can assume p is
    // non-NULL.
    //
    // OPTIONS ARE CARRIED AS AN INTENT, NOT AS A FRAGMENT.
    // `opt_intent`/`opt_value` are panduck's own vocabulary ('attributes',
    // 'all'); the reader's spelling for it comes from the registry and is
    // RENDERED by panduck_reader_option_for, which validates before emitting.
    // Nothing a registrant supplied is interpolated as SQL. See ReaderOption in
    // reader_registry.hpp for why a stored fragment was rejected.
    //
    // THIS IS THE ONE IMPLEMENTATION, and panduck_read_arms below delegates to
    // it with the 'default' sentinel. Written the other way round -- arms_opt
    // as a copy of arms with an extra concat -- the three silent-data-loss
    // defects documented above would have to stay correct in two bodies at
    // once, and the byte-identity property Task 4 asserts would be a
    // coincidence between two strings rather than a consequence of running one
    // builder. `reader_params` IS A NAMED PARAMETER, NOT A FIFTH POSITIONAL
    // ONE, deliberately: the string assertions above and the whole-suite
    // byte-identity property (Task 4) call this builder positionally with
    // exactly four arguments, and a new required argument would break every one
    // of them for a feature that is off by default. `MAP {}` as the default
    // renders through panduck_render_params to '', so an unchanged call is
    // unchanged SQL. WHAT NAME DOES POLICY KNOW THIS SOURCE BY? One definition,
    // used by every gate, because four copies of a coalesce is how they drift
    // apart.
    //
    // The CASE is the interesting half. Coalescing straight to 'code' was
    // wrong: a reader registered with an EMPTY reader_ext has no format
    // (RegistryFieldFun maps empty to NULL), so it looked like the code
    // fallback and `SET panduck_disabled_readers='code'` killed it with the
    // message "reader for format 'code' is disabled" -- naming a fallback that
    // was never going to run. Measured. Now such a reader answers NULL here,
    // panduck_reader_enabled(NULL) is NULL, the gate's WHEN is not taken, and
    // it reads.
    //
    // That leaves it UNGATEABLE, which is a real limitation and the honest one:
    // it has no name for a policy to refuse it by. A reader registered WITH a
    // reader_ext is gateable under that extension's name. IS THE INSTALLED
    // duck_block_utils AT LEAST THIS SPEC VERSION?
    //
    // Asked of duck_block_spec_version(), which is duck_block_utils' own
    // published scalar and present in every build panduck has ever seen, so the
    // question is answered by the INSTALLED extension rather than by whatever
    // panduck compiled against. Compared numerically, not as strings: '6.10'
    // sorts before '6.5' lexically and would silently pick the wrong branch the
    // first time a minor version reaches double digits.
    //
    // NOT a C++ catalog lookup, though "does this function exist" is the more
    // direct question. DuckDB's Catalog::GetEntry takes an EntryLookupInfo in
    // v1.5.5, and this repo has already been bitten once this week by an
    // executor API that v2.0 removed -- see RegistryFieldFun.
    // duck_block_spec_version() is a stable public surface in both.
    {DEFAULT_SCHEMA,
     "panduck_duck_block_spec_at_least",
     {"maj", "min", nullptr},
     {{nullptr, nullptr}},
     "coalesce(try_cast(split_part(duck_block_spec_version(), '.', 1) AS "
     "INTEGER) > maj "
     "  OR (try_cast(split_part(duck_block_spec_version(), '.', 1) AS INTEGER) "
     "= maj "
     "      AND try_cast(split_part(duck_block_spec_version(), '.', 2) AS "
     "INTEGER) >= min), false)"},

    // ONE SPELLING FOR doc_render's OUTPUT FORMAT. Accepts what panduck's own
    // resolver returns ('markdown') alongside the short form ('md'), and
    // 'plain' for 'text', so doc_render(src, panduck_resolved_format(src,
    // NULL)) composes. Anything else passes through unchanged so the error
    // names what the caller actually wrote.
    //! panduck_renumber_blocks -- give a block list contiguous element_order
    //! from `base`.
    //!
    //! SEPARATE FROM THE EXPANDER because a lambda cannot contain a subquery,
    //! and computing the base needs a second pass over the same list.
    //! Referencing `blocks` twice inside one macro put a subquery in a lambda
    //! and DuckDB refused it:
    //!     Binder Error: subqueries in lambda expressions are not supported
    //! Passing the base in as a plain parameter sidesteps that entirely.
    {DEFAULT_SCHEMA,
     "panduck_renumber_blocks",
     {"bs", "base", nullptr},
     {{nullptr, nullptr}},
     "list_transform(bs, lambda pd_e, pd_i: {kind: pd_e.kind, element_type: "
     "pd_e.element_type, "
     "  content: pd_e.content, level: pd_e.level, encoding: pd_e.encoding, "
     "attributes: pd_e.attributes, "
     // THE CAST IS REQUIRED, not tidiness: a list index is BIGINT, so `i - 1 +
     // base` widens and duck_blocks_toc_structs rejected the result outright --
     //   No function matches ... element_order BIGINT
     //   Candidate functions: ... element_order INTEGER
     // The vocabulary's seven columns are a TYPE; widening one leaves a list
     // that is still shaped like duck_blocks and no longer binds where
     // duck_blocks bind.
     "  element_order: (pd_i - 1 + base)::INTEGER})"},

    //! THE IMPLEMENTATION. panduck_expand_embedded below is a thin gate in
    //! front of it.
    //!
    //! SPLIT FOR THE SAME REASON read_pdf_blocks IS: a macro body binds LAZILY,
    //! on invocation. This body names parse_markdown_to_duck_blocks, which the
    //! `markdown` COMMUNITY EXTENSION provides. Without it, binding fails
    //! before any guard inside could run and the caller gets a Catalog Error
    //! naming a function they never typed -- issue #25's exact shape. A wrapper
    //! that decides NOT to call this one never binds it.
    //!
    //! WHY THIS EXISTS AT ALL. The ipynb reader holds a markdown cell as one
    //! `raw` block, and that is deliberate: delegation lives in the SQL layer,
    //! so a C++ reader that parsed markdown would make its output depend on
    //! which extensions are installed. The comment there calls it "a deferral
    //! rather than a resting place", to be "discharged by a post-parse helper
    //! for embedded formats". THIS IS THAT HELPER. It parses in the SQL layer,
    //! where delegation already lives, so the isolation is preserved rather
    //! than traded away.
    //!
    //! LEVELS ARE OFFSET, NOT COPIED. The parsed blocks come back at their own
    //! depth -- 1 for blocks, 2 for inlines -- while the raw block they replace
    //! sits at some depth inside the host document (2, under the notebook's
    //! cell div). Splicing them unshifted would put a heading at the same level
    //! as the div that contains it, discarding the nesting the host reader was
    //! careful to record. `e.level + x.level - 1` preserves it.
    //!
    //! A BLOCK WITH NO EXPANDABLE FORMAT PASSES THROUGH UNTOUCHED, so this is a
    //! no-op on any document with no embedded fragment -- measured:
    //! two_pages.source.md is 51 blocks in and 51 out, unchanged.
    {DEFAULT_SCHEMA,
     "panduck_expand_embedded_impl",
     {"blocks", nullptr},
     {{nullptr, nullptr}},
     // LAMBDA VARIABLES ARE NAMED pd_blk / pd_sub / pd_ord, NOT x / e / y,
     // because a macro's lambda parameter can be shadowed by the CALLER's table
     // alias. Measured:
     //     SELECT len(panduck_expand_embedded(list(x))) FROM
     //     read_panduck_doc(...) x
     // resolved `x.element_type` inside the lambda to the caller's alias
     // instead of the lambda's own binding and failed with
     //     Binder Error: column "element_type" must appear in the GROUP BY
     //     clause
     // -- an error naming a column the caller never grouped, about a lambda
     // they cannot see. A short generic name in a macro body is a name the
     // caller can collide with.
     //
     // `lambda x: ...`, NEVER `x -> ...` (#65). DuckDB 1.5.5 prints a
     // deprecation WARNING on stdout for the arrow form -- inside every
     // consumer's output -- and from 2.0 the default lambda_syntax rejects it
     // at bind time. `make check-lambda-syntax` scans every SQL string in src/
     // for it, because without the markdown extension these lambdas are never
     // bound and a test cannot see them.
     // EMBEDDED DATA BECOMES TABLES TOO (#188). The outer call turns every csv, tsv,
     // json and jsonl code block, the host's own and any a markdown fragment just
     // produced, into a `table` block. It runs AFTER the splice, so a fence inside an
     // ipynb markdown cell converts as well. It is a C++ scalar and needs no other
     // extension.
     "panduck_blocks_parse_embedded(panduck_renumber_blocks("
     "  flatten(list_transform(blocks, lambda pd_blk: "
     "    CASE WHEN pd_blk.element_type = 'raw' "
     "          AND pd_blk.attributes['format'] = 'markdown' "
     "         THEN "
     "list_transform(parse_markdown_to_duck_blocks(pd_blk.content), "
     "                lambda pd_sub: {kind: pd_sub.kind, element_type: "
     "pd_sub.element_type, "
     "                      content: pd_sub.content, "
     "                      level: pd_sub.level + pd_blk.level - 1, "
     "                      encoding: pd_sub.encoding, attributes: "
     "pd_sub.attributes, "
     "                      element_order: pd_sub.element_order}) "
     "         ELSE [pd_blk] END)), "
     // THE ORIGIN IS PRESERVED, NOT NORMALISED. Readers disagree about it:
     // every panduck-native reader starts element_order at 0, while .md starts
     // at 1 because the markdown extension does and panduck passes it through.
     // Forcing a base here would silently renumber one of them, so the input's
     // own origin is kept and the disagreement stays visible where it belongs
     // -- upstream.
     "  coalesce(list_min(list_transform(blocks, lambda pd_ord: "
     "pd_ord.element_order)), 0)))"},

    //! panduck_expand_embedded(blocks) -- replace embedded-format `raw` blocks
    //! with their parsed contents. Gated, so a missing markdown extension is
    //! refused in panduck's words rather than as a catalog error naming a
    //! function the caller never wrote.
    {DEFAULT_SCHEMA,
     "panduck_expand_embedded",
     {"blocks", nullptr},
     {{nullptr, nullptr}},
     "CASE WHEN NOT panduck_ensure_extension('markdown') "
     "     THEN error('panduck: expanding an embedded markdown fragment needs "
     "the markdown '|| "
     "                'extension (INSTALL markdown FROM community)') "
     "     ELSE panduck_expand_embedded_impl(blocks) END"},

    //! Wrap a generated reader query so its rows come back expanded. Exists so
    //! READ_DOC_MACRO can opt in with ONE call rather than duplicating the
    //! SQL-generating CASE, whose comments record measured decisions and should
    //! not be moved to gain a parameter.
    {DEFAULT_SCHEMA,
     "panduck_wrap_expand",
     {"sql", "flag", nullptr},
     {{"with_filename", "false"}, {nullptr, nullptr}},
     // WITH `filename`, EXPANSION RUNS ONCE PER FILE AND THE COLUMN IS PUT BACK. The
     // expander rebuilds every block from the canonical seven fields, so an eighth
     // `filename` column was dropped without a word; and it took every file's blocks as
     // ONE list, so element_order ran on across files. Each group is the blocks of one
     // file, in the order the arms produced them (pd_seq), and the groups come back in
     // file order.
     "CASE WHEN NOT flag THEN sql "
     "     WHEN NOT panduck_ensure_extension('markdown') "
     "       THEN error('panduck: expand_embedded needs the markdown extension "
     "' || "
     "                  '(INSTALL markdown FROM community)') "
     "     WHEN with_filename "
     "       THEN 'SELECT u.*, pd_fn AS filename FROM (SELECT pd_fn, "
     "unnest(panduck_expand_embedded(pd_bl)) AS u FROM (SELECT pd_fn, pd_bl "
     "FROM (SELECT b.filename AS pd_fn, min(b.pd_seq) AS pd_first, "
     "list({kind: b.kind, element_type: b.element_type, content: b.content, "
     "level: b.level, encoding: b.encoding, attributes: b.attributes, "
     "element_order: b.element_order} ORDER BY b.pd_seq) AS pd_bl FROM "
     "(SELECT row_number() OVER () AS pd_seq, * FROM (' || sql || ')) b "
     "GROUP BY b.filename) ORDER BY pd_first))' "
     "     ELSE 'SELECT u.* FROM (SELECT "
     "unnest(panduck_expand_embedded(list(b))) ' || "
     "          'AS u FROM (' || sql || ') b)' END"},

    {DEFAULT_SCHEMA,
     "panduck_render_format",
     {"f", nullptr},
     {{nullptr, nullptr}},
     "CASE lower(f) WHEN 'markdown' THEN 'md' WHEN 'plain' THEN 'text' ELSE f "
     "END"},

    {DEFAULT_SCHEMA,
     "panduck_policy_format",
     {"src", "fmt", nullptr},
     {{nullptr, nullptr}},
     // The fallback chain, and each link is load-bearing:
     //
     //   1. the resolved format          -- what a builtin, or a user entry
     //   with a
     //                                      reader_ext, is known as
     //   2. the REGISTRY KEY, dot stripped -- what an entry with NO format is
     //   known as
     //   3. 'code'                       -- only when nothing claimed the
     //   source at all
     //
     // LINK 2 IS THE FROZEN ONE, and it is why this is not merely a coalesce.
     // The chain started as `resolved_format, then 'code'`, which killed a
     // formatless reader whenever the fallback was disabled. Replacing 'code'
     // with NULL fixed that and opened a ONE-STATEMENT BYPASS of the entire
     // control, because Register() REPLACES a row rather than shadowing it:
     //
     //     SET panduck_disabled_readers = 'odt';
     //     CALL panduck_register_doc_reader('', 'read_odt_blocks', ['.odt']);
     //
     // gave the row an empty format, NULL here, and odt read again -- 54 rows,
     // and 180 through a glob. Naming by the registry KEY closed that for
     // '.odt' and NOT in general: where key and format differ, re-registering
     // '.md' renamed it from 'markdown' to 'md' and a denylist naming
     // 'markdown' stopped applying. Also measured.
     //
     // So policy asks what panduck NATIVELY calls the extension, from a map
     // frozen at registry construction that no registration can reach. A
     // builtin format cannot be renamed out of a denylist by any statement a
     // user can write.
     //
     // BUILTIN BEATS LIVE, deliberately. Pointing '.md' at some other reader
     // does not escape a 'markdown' denylist -- the operator disabled reading
     // markdown files, and that is what they get. A reader for an extension
     // panduck does NOT ship keeps its own name through links 3 and 4.
     "coalesce(nullif(fmt, 'auto'), "
     "         panduck_builtin_format_for(src), "
     "         panduck_format_for(src), "
     "         ltrim(panduck_registry_key_for(src), '.'), "
     "         CASE WHEN panduck_reader_function_for(src) IS NULL THEN 'code' "
     "END)"},

    {DEFAULT_SCHEMA,
     "panduck_read_arms_opt",
     {"paths", "with_filename", "opt_intent", "opt_value", nullptr},
     {{"reader_params", "MAP {}"}, {nullptr, nullptr}},
     // THE NULL `with_filename` REFUSAL IS REPEATED HERE rather than left to
     // dispatch, and in dispatch's exact words. This builder is directly
     // callable and directly tested, so a guard living only in READ_DOC_MACRO
     // would leave the two call sites disagreeing about the same argument --
     // which is the defect shape fixed for `pages` one round earlier, where
     // dispatch coalesced a NULL that read_pdf_blocks refused.
     //
     // `reader_params` GETS THE SAME TREATMENT, for the same reason:
     // READ_DOC_MACRO refuses reader_params IS NULL before ever reaching this
     // builder, but this builder is called directly (see the test suite), so a
     // caller going straight to panduck_read_arms_opt(..., reader_params :=
     // NULL) must hit the same refusal rather than reach panduck_render_params,
     // whose own null handling would otherwise concatenate a NULL through the
     // whole arm exactly as an unguarded `with_filename` used to.
     "CASE WHEN with_filename IS NULL "
     "     THEN error('panduck: cannot use NULL as argument for \"filename\"') "
     "     WHEN reader_params IS NULL "
     "     THEN error('panduck: cannot use NULL as argument for "
     "\"reader_params\"') "
     // POLICY, PER PATH. The dispatcher's gate sits on the single-path branch,
     // and the PLURAL branch does not pass through it -- it funnels straight
     // here -- so a guard only there was walked around by spelling the source
     // as a glob: with odt disabled,
     // '*.odt' returned 180 rows and ['constructs.odt'] returned 54. Every
     // single-path assertion passed while that was true, which is why the
     // bypass got written at all.
     //
     // Per PATH, and a REFUSAL rather than a filter: a mixed list must not
     // become readable by containing one allowed format, and dropping the
     // disallowed members would silently return fewer documents than were asked
     // for -- the data-loss shape this builder already carries three other
     // guards against.
     "     WHEN len(list_filter(paths, lambda p: NOT panduck_reader_enabled("
     "              panduck_policy_format(p, 'auto')))) > 0 "
     "     THEN error('panduck: reader for format ''' || "
     "                (panduck_policy_format(list_filter(paths, lambda p: "
     "                  NOT panduck_reader_enabled(panduck_policy_format(p, "
     "'auto')))[1], 'auto')) || "
     "                ''' is disabled (see panduck_enabled_readers and "
     "panduck_disabled_readers)') "
     "     ELSE "
     "array_to_string(list_transform(paths, lambda p: "
     "  CASE WHEN p IS NULL "
     "       THEN error('panduck: a multi-document source contains a NULL "
     "path') "
     "       WHEN panduck_reader_function_for(p) IS NULL "
     "            AND panduck_format_for(p) IN ('yaml', 'toml') "
     "       THEN 'SELECT ''block'' AS kind, ''metadata'' AS element_type, content AS content, "
     "1 AS level, ''' || panduck_format_for(p) || ''' AS encoding, "
     "MAP {''role'': ''document''} AS attributes, 0 AS element_order' || "
     "            CASE WHEN with_filename THEN ', ' || panduck_quote(p) || ' AS filename' "
     "                 ELSE '' END || ' FROM read_text(' || panduck_quote(p) || ')' "
     "       WHEN panduck_reader_function_for(p) IS NULL "
     "       THEN error('panduck: ' || p || ' (' || "
     "coalesce(panduck_format_for(p), 'unknown') || "
     "                  ') cannot be read in a multi-document call yet') "
     "       ELSE CASE WHEN panduck_reader_extension_for(p) IS NULL "
     "                 OR "
     "panduck_ensure_extension(panduck_reader_extension_for(p)) "
     "            THEN 'SELECT *' || CASE WHEN with_filename THEN ', ' || "
     "panduck_quote(p) || ' AS filename' "
     "                               ELSE '' END || "
     "                 ' FROM ' || panduck_reader_function_for(p) || '(' || "
     "panduck_quote(p) || "
     "                 CASE WHEN panduck_reader_option_for(p, opt_intent, "
     "opt_value) = '' THEN '' "
     "                      ELSE ', ' || panduck_reader_option_for(p, "
     "opt_intent, opt_value) END || "
     "                 panduck_render_params(reader_params) || ')' "
     "            ELSE error('panduck: ' || p || ' needs the ' || "
     "panduck_reader_extension_for(p) || "
     "                       ' extension') END "
     "       END), "
     "  ' UNION ALL ') END"},

    // Arms with no option requested. Kept as its own name because it is what
    // every caller that has nothing to ask for should read like, and because
    // the suite asserts its output as a string; 'default' is the sentinel that
    // makes the option render to ''.
    {DEFAULT_SCHEMA,
     "panduck_read_arms",
     {"paths", "with_filename", nullptr},
     {{nullptr, nullptr}},
     "panduck_read_arms_opt(paths, with_filename, NULL, 'default')"},

    // The unpack column list, defined once. Only LIST-producing branches use
    // it; flat branches pass SELECT * through, which has no positional list to
    // transpose.
    {DEFAULT_SCHEMA,
     "panduck_block_cols",
     {nullptr},
     {{nullptr, nullptr}},
     "'b.kind, b.element_type, b.content, b.level, b.encoding, b.attributes, "
     "b.element_order'"},

    // Pure expressions over C++ scalars -- safe to inline into query()'s
    // argument.
    {DEFAULT_SCHEMA,
     "panduck_resolved_format",
     {"src", "fmt", nullptr},
     {{nullptr, nullptr}},
     "coalesce(nullif(fmt, 'auto'), panduck_format_for(src))"},

    {DEFAULT_SCHEMA,
     "panduck_supported_paths",
     {nullptr},
     {{nullptr, nullptr}},
     "(SELECT list(r.ext ORDER BY r.ext) FROM panduck_reader_registry() r)"},

    {DEFAULT_SCHEMA,
     "panduck_read_blocks",
     {"src", nullptr},
     {{"format", "'auto'"}, {"pages", "''"}, {nullptr, nullptr}},
     // No ::duck_block cast: that named type belongs to duck_block_utils, and
     // panduck must answer without it. The struct is structurally identical, so
     // it still casts implicitly wherever a duck_block[] is wanted. ORDER BY
     // element_order is not decoration. doc_section slices this list by
     // position, so the order has to be GUARANTEED rather than incidental -- a
     // bare list() over a table function preserves emission order today but
     // nothing in the contract says it must, and a reordering would surface as
     // a slicing bug far from its cause.
     "(SELECT list(b ORDER BY b.element_order) FROM read_panduck_doc(src, "
     "format := format, pages := pages) b)"},

    // doc_render(src, format) -- render a document to a FORMAT.
    // duck_block_utils deleted its doc_render when it stopped depending on
    // format extensions; panduck is the right home because rendering to md/html
    // IS format IO. 'text' delegates to duck_blocks_to_text, which is a C++
    // scalar and therefore reachable; 'ansi' is not wired up -- see the
    // reachability note above the doc_toc macro.
    {DEFAULT_SCHEMA,
     "doc_render",
     {"src", "output_format", nullptr},
     {{"format", "'auto'"}, {nullptr, nullptr}},
     "(SELECT r FROM query("
     "  CASE"
     // OUTPUT-FORMAT SYNONYMS, so panduck's own two functions compose. The
     // resolver returns 'markdown' and this took only 'md', so
     //   doc_render(src, panduck_resolved_format(src, NULL))
     // -- the obvious composition, and the first thing a consumer reaches for,
     // since resolved_format is what you would use to fill this argument --
     // raised "markdown is not one of them". 'html' spells the same in both
     // vocabularies and worked, which made the gap read as arbitrary rather
     // than as a real distinction between input and output format names.
     // Reported by duckeye, measured rather than read from the docs.
     //
     // Normalised once here rather than by adding arms below, so every later
     // branch and the error message see one spelling. Same as doc_toc: `format`
     // is rendered into SQL text through panduck_quote, which coalesces NULL to
     // '', so a NULL never reaches read_panduck_doc as a NULL and surfaced as
     // the "This is a panduck bug" arm instead. Measured.
     "    WHEN format IS NULL"
     "      THEN error('panduck: cannot use NULL as argument for \"format\"')"
     // Single document only, for the same reason as doc_toc: rendering a glob
     // concatenated three documents into 344 characters with no separator and
     // no way to tell where one ended. Resolves rather than shape-tests, so
     // one-match globs and one-element lists render; a list used to leak
     // replace(VARCHAR[], ...) from panduck_quote.
     "    WHEN len(panduck_source_list(src)) > 1"
     "      THEN error('panduck: doc_render takes a single document; a glob or "
     "list would ' ||"
     "                 'concatenate them. Use read_panduck_doc(src, filename "
     ":= true) and ' ||"
     "                 'render each document separately')"
     "    WHEN panduck_render_format(output_format) = 'md' AND "
     "panduck_ensure_extension('markdown')"
     "      THEN 'SELECT duck_blocks_to_md(panduck_read_blocks(' || "
     "panduck_quote(panduck_source_list(src)[1]) ||"
     "           ', format := ' || panduck_quote(format) || ')) AS r'"
     "    WHEN panduck_render_format(output_format) = 'html' AND "
     "panduck_ensure_extension('webbed')"
     "      THEN 'SELECT duck_blocks_to_html(panduck_read_blocks(' || "
     "panduck_quote(panduck_source_list(src)[1]) ||"
     "           ', format := ' || panduck_quote(format) || ')) AS r'"
     "    WHEN panduck_render_format(output_format) = 'text' AND "
     "panduck_ensure_extension('duck_block_utils')"
     "      THEN 'SELECT duck_blocks_to_text(panduck_read_blocks(' || "
     "panduck_quote(panduck_source_list(src)[1]) ||"
     "           ', format := ' || panduck_quote(format) || ')) AS r'"
     // output_format IS COALESCED (round-2 error() audit): a caller can write
     // doc_render(src, NULL), which matches none of the WHEN clauses above
     // (each requires output_format to literally equal a string, and NULL =
     // 'md' is NULL, not TRUE) and falls to this ELSE with output_format itself
     // NULL. Without the coalesce the concatenation is NULL and error(NULL)
     // silently returns NULL instead of raising. TWO DIFFERENT FAILURES, TOLD
     // APART. This said "<x> is unsupported or its extension is not installed"
     // for both, which makes the caller guess: 'md' IS supported, and a user
     // without the markdown extension was told their format might be the
     // problem. Issue #25 is the same shape -- an error that does not name what
     // to do next.
     "    WHEN panduck_render_format(output_format) IN ('md', 'html', 'text')"
     "      THEN error('panduck: doc_render ' || output_format || ' needs the "
     "' ||"
     "                 CASE panduck_render_format(output_format) WHEN 'md' "
     "THEN 'markdown' WHEN 'html' THEN 'webbed'"
     "                                    ELSE 'duck_block_utils' END ||"
     "                 ' extension; see panduck_dependencies()')"
     "    ELSE error('panduck: doc_render supports md (markdown), html, and "
     "text (plain); ' ||"
     "               coalesce(output_format, '<NULL>') || ' is not one of "
     "them')"
     "  END))"},

    {nullptr, nullptr, {nullptr}, {{nullptr, nullptr}}, nullptr}};

// PDF API compatibility: pdf_text identifies the consolidated API. Choose SQL
// before binding so neither branch names an unavailable element reader.
//
// read_pdf_blocks(src, pages := '') -- PDF into duck_blocks, with real page
// selection.
//
// WHY THE ELEMENTS ROUTE AND NOT pdf_to_markdown. read_panduck_doc's pdf branch
// goes through parse_markdown_to_duck_blocks(pdf_to_markdown(src)), and
// pdf_to_markdown takes a PATH AND NOTHING ELSE -- measured: [col0] VARCHAR. So
// that route cannot select pages at all. pdf_pages(src, dest, spec) can, but it
// WRITES A NEW PDF and returns its path, which is a filesystem side effect
// inside a SELECT and does not belong in a read path. read_pdf_elements takes
// first_page/last_page natively. The consolidated spelling is read_pdf with
// grain := 'element'; both spellings expose the same bounded element stream.
//
// THE TRADE IS REAL AND MEASURED, NOT HIDDEN. Against the same document read as
// ODT: the elements route KEEPS list structure that pdf_to_markdown flattens
// (two list_items vs "• bullet one • bullet two" jammed into one paragraph),
// and LOSES inline emphasis that pdf_to_markdown keeps (**bold** survives
// markdown, not elements). Neither route dominates. Page selection is the thing
// a caller asked for by name, so it wins here; the emphasis loss is a
// divergence, recorded as one.
//
// HEADING LEVELS ARE RANKED OVER THE WHOLE DOCUMENT, THEN THE CONTENT IS
// SLICED, and the order matters. PDF has no heading levels -- only font sizes
// -- so level is dense_rank over distinct heading font sizes. Rank within the
// SLICE and a section cut out of the middle of a document comes back with its
// headings promoted to level 1, because it is the largest thing in its own
// slice. Measured on a two-page fixture: ranked per-slice, "Page Two Heading"
// reads heading_level=1 alone and 2 in the full document -- the same heading
// changing depth depending on what you asked for. Ranked document-wide it stays
// 2 either way. The cost is that the level scan reads the whole document even
// when one page is wanted, so `pages` selects CONTENT rather than saving work.
//
// THIS BODY CARRIES NO GATE BECAUSE THE GATE IS ONE LEVEL UP -- read_pdf_blocks
// is a wrapper that decides whether to call this at all. See its comment.
//
// THIS COMMENT USED TO SAY GATING WAS IMPOSSIBLE, and that was wrong. It
// claimed a guard "would have to run before the binder resolves
// read_pdf_elements, which it cannot", so a direct call could only ever give a
// catalog error. The premise is right -- binding does precede evaluation -- and
// the conclusion did not follow: A MACRO BODY IS BOUND LAZILY, ON INVOCATION,
// so a wrapper that declines to call this one never binds read_pdf_elements at
// all. An external user hit the catalog error (#25) while that reasoning sat
// here discouraging anyone from retrying.
//
// A WRONG RECORDED REASON IS WORSE THAN NONE: it stops the next person
// re-testing. So the measurement is written down rather than the conclusion --
// test/sql/pdf_missing_extension.test calls read_pdf_blocks with
// extension_directory pointed at an empty directory and asserts panduck's named
// error. If DuckDB ever binds macro bodies eagerly, that test fails with a
// catalog error and says so, instead of this paragraph quietly becoming true
// again. doc_section(src, section, format := 'auto') -- the blocks under one
// heading.
//
// PATH IN, BLOCKS OUT, which is why this does not wrap duck_block_utils'
// section functions even though they exist and this file's docs said it would.
// Measured on build 3f2a0f0: duck_blocks_get_section(blocks, pattern,
// output_format) returns VARCHAR
// -- a RENDERED string -- for every output_format including 'blocks', and
// duck_blocks_sections_like returns (section, start_order, content), also
// rendered. Both are useful and neither gives back duck_blocks, so wrapping
// either would make doc_section the only doc_* that reads a path and hands back
// text instead of a queryable table. Slicing panduck's own stream keeps the
// composition -- the result feeds doc_toc, the pandoc writer, and every
// duck_block consumer, because it IS duck_blocks. It also drops a dependency:
// those functions need the json extension loaded, and this needs nothing.
//
// THE BOUNDARY IS "the next heading at the same level or higher", not "the next
// heading". A section CONTAINS its subsections, which is what makes
// doc_section('Chapter 2') mean what a reader expects rather than stopping at
// the first sub-heading. Verified against a fixture built for exactly this:
// sections.html is h1/h2/h1/h2 so a slice must actually STOP. The first fixture
// tried had every section running to end-of-document, which would have let a
// missing boundary pass -- 41 and 40 rows out of 54, both simply the tail.
//
// MATCHES CONTENT OR id, because a heading's TEXT is what a person names and
// its id is what a link names, and an HTML document has both. try_cast on
// heading_level rather than a cast: the attribute is absent on non-headings and
// need not be numeric, and a hard cast would turn a malformed attribute into an
// error for the whole document. doc_container(src, id, format := 'auto') -- the
// blocks inside one identified container.
//
// SIBLING OF doc_section, DIFFERENT AXIS. doc_section walks HEADINGS and its
// boundary is heading_level, so it answers "the prose under this title".
// doc_container walks the STRUCTURAL nesting in `level` and answers "what is
// inside this box" -- a div, a section, an article, a list, a blockquote. Those
// are different questions and a document can disagree about them: a <div> can
// hold three headings, and a heading's section can run across several divs.
//
// THE BOUNDARY IS `level`, WHICH READERS ALREADY MAINTAIN. A container at depth
// N owns the blocks after it while depth > N, ending at the next block whose
// depth is <= N. Nothing format-specific is involved, so this works for any
// reader that nests -- it is HTML today only because HTML is where ids come
// from.
//
// MATCHES ANY BLOCK CARRYING THE id, not only containers, and that is
// deliberate: a caller naming an id should get what that id labels, whether the
// emitter called it a div, a section or a figure. A leaf with an id yields just
// itself, which is the correct answer rather than an empty one.
//
// `id` IS NOT CANONICAL VOCABULARY -- measured: the duck_block vocabulary
// publishes seven ATTR_ constants (role, key, heading_level, list_type,
// source_type, pandoc_ast, ordered) and identity is not among them, though the
// spec's per-element attribute table does describe id. A proposal to publish
// ATTR_ID is with duck_block_utils. Until it lands this reads a key by literal,
// exactly as webbed writes it by literal, and the two agree by convention
// rather than by contract. doc_section already carries the same exposure.
//
// WHICH BLOCKS CARRY AN id DEPENDS ON THE INSTALLED webbed, not on panduck.
// Before webbed#142/#143 only div, section/article and heading kept it, so <ul
// id="steps"> was unaddressable; after, every block keeps it. This macro is
// correct either way and simply finds more.
const DefaultTableMacro DOC_CONTAINER_MACRO = {DEFAULT_SCHEMA,
                                               "doc_container",
                                               {"src", "id", nullptr},
                                               {{"format", "'auto'"}, {"expand_embedded", "false"}, {nullptr, nullptr}},
                                               R"SQL(
WITH b AS (SELECT * FROM read_panduck_doc(
    -- SINGLE DOCUMENT ONLY, refused by name rather than interleaved silently. This slices by
    -- element_order, which RESTARTS per document, so a glob or a list does not widen the
    -- section -- it stacks several documents at the same element_order values with no
    -- filename to separate them. Measured before this guard: '*.html' returned 12 rows at
    -- element_order 0,0,0,1,1,1,... from three different documents.
    --
    -- THE TEST IS HOW MANY DOCUMENTS THE SOURCE RESOLVES TO, not what shape it is written
    -- in. An earlier version tested the shape -- typeof(src) LIKE '%[]' OR
    -- panduck_is_glob(...) -- and refused three things that cannot interleave: a glob
    -- matching exactly one file, a single-element list, and a REAL FILE whose NAME contains
    -- `[` or `?`, which is an ordinary shape for a downloaded file and read fine before the
    -- guard existed. Interleaving needs two documents; one document is one document however
    -- it is spelled.
    --
    -- panduck_source_list is the same expansion read_panduck_doc performs, so the two agree
    -- on OUTCOMES rather than merely on a predicate. A glob matching nothing raises
    -- panduck's own "no files matched" from inside that call, which is the message it would
    -- have raised anyway. The message names the alternative, because a caller who globbed
    -- wanted provenance and read_panduck_doc(..., filename := true) is what gives it.
    CASE WHEN len(panduck_source_list(src)) > 1
         THEN error('panduck: doc_container takes a single document; element_order restarts '
                    'per document, so a glob or list interleaves them. Use '
                    'read_panduck_doc(src, filename := true) for multiple documents')
         -- The RESOLVED path, not src::VARCHAR: a single-element list would otherwise
         -- stringify to '[path]' and fail to open. Resolving also normalises the three
         -- spellings of one document -- plain path, one-match glob, one-element list -- to
         -- the identical string, measured.
         ELSE panduck_source_list(src)[1] END, format := format,
    expand_embedded := expand_embedded)),
c AS (SELECT element_order AS o, level AS lv
      FROM b WHERE attributes['id'] = id
      ORDER BY element_order LIMIT 1),
stop AS (SELECT min(b.element_order) AS o
         FROM b, c
         WHERE b.element_order > c.o AND b.level <= c.lv)
SELECT b.kind, b.element_type, b.content, b.level, b.encoding, b.attributes, b.element_order
FROM b, c
WHERE b.element_order >= c.o
  AND (b.element_order < (SELECT o FROM stop) OR (SELECT o FROM stop) IS NULL)
ORDER BY b.element_order
)SQL"};

//! doc_section, with `match` selecting how `section` is compared to a heading.
//!
//! `match := 'exact'` (THE DEFAULT, unchanged) is `content = section OR id =
//! section`. `match := 'contains'` is duckeye's -S predicate: `content ILIKE
//! '%section%' ESCAPE '\\' OR id = section` -- the title as a case-insensitive
//! substring, the id still whole.
//!
//! SUBSTRING IS OPT-IN RATHER THAN THE DEFAULT. ILIKE can only ever return MORE
//! rows than the exact predicate, never fewer, so flipping the default would
//! silently widen every existing verbatim-title lookup. duckeye offered "either
//! a substring mode on doc_section or a sibling that takes a pattern"; a mode
//! keeps ONE span implementation, which matters because the span arithmetic is
//! the part both tools independently got right and is the part worth not
//! duplicating.
//!
//! CONTAINS CHANGES THE CARDINALITY, which is the whole reason this body was
//! rewritten rather than patched. Exact took the FIRST matching heading (LIMIT
//! 1); a substring can match several, so there are now several spans, and a
//! span CONTAINED by another must be dropped -- otherwise searching a word that
//! appears in both a chapter and a subsection inside it prints the child twice.
//! duckeye: "easy to miss until someone searches for a word that appears in two
//! nested headings". Spans here are properly nested or disjoint (that is what
//! bounding on heading level gives you), so dropping the contained ones leaves
//! a disjoint set and no block can be emitted twice.
//!
//! TWO INPUTS, ONE SPAN (#162). doc_section reads a path; doc_section_blocks takes a
//! duck_blocks LIST, for blocks that never were a file -- a zim entry, stdin, a Pandoc
//! AST, a code AST. Each input is a HEAD that defines the CTE `b`, and both heads end in
//! the same DOC_SECTION_SPAN text, so the span arithmetic exists once.
//!
//! THE HEAD'S CONTRACT. `b` has the seven duck_block columns plus `src_order`.
//! `element_order` in `b` is the key the span walks, and it must be unique. `src_order`
//! is what the result reports as element_order. A path reader numbers its blocks
//! uniquely, so its head copies element_order to src_order. A LIST need not be unique:
//! element_order restarts per document, so a list that joins two documents repeats it.
//! The list head therefore keys on LIST POSITION and keeps the block's own
//! element_order in src_order. Measured on duckeye's four routes (2026-11-10): each list
//! was unique and sorted from 0, so position and element_order agree there.
//!
//! A TABLE MACRO, NOT A SCALAR. The duckeye session measured a scalar macro over a
//! 72,000-block list: it ran out of memory at 6.1 GiB. A table macro with the same body
//! matched duckeye's time and output.
static const std::string DOC_SECTION_PATH_HEAD = R"SQL(
WITH b AS MATERIALIZED (SELECT *, element_order AS src_order, '' AS fn FROM read_panduck_doc(
    -- SINGLE DOCUMENT ONLY, refused by name rather than interleaved silently. This slices by
    -- element_order, which RESTARTS per document, so a glob or a list does not widen the
    -- section -- it stacks several documents at the same element_order values with no
    -- filename to separate them. Measured before this guard: '*.html' returned 12 rows at
    -- element_order 0,0,0,1,1,1,... from three different documents.
    --
    -- THE TEST IS HOW MANY DOCUMENTS THE SOURCE RESOLVES TO, not what shape it is written
    -- in. An earlier version tested the shape -- typeof(src) LIKE '%[]' OR
    -- panduck_is_glob(...) -- and refused three things that cannot interleave: a glob
    -- matching exactly one file, a single-element list, and a REAL FILE whose NAME contains
    -- `[` or `?`, which is an ordinary shape for a downloaded file and read fine before the
    -- guard existed. Interleaving needs two documents; one document is one document however
    -- it is spelled.
    --
    -- panduck_source_list is the same expansion read_panduck_doc performs, so the two agree
    -- on OUTCOMES rather than merely on a predicate. A glob matching nothing raises
    -- panduck's own "no files matched" from inside that call, which is the message it would
    -- have raised anyway. The message names the alternative, because a caller who globbed
    -- wanted provenance and read_panduck_doc(..., filename := true) is what gives it.
    CASE WHEN len(panduck_source_list(src)) > 1
         THEN error('panduck: doc_section takes a single document; element_order restarts '
                    'per document, so a glob or list interleaves them. Use '
                    'read_panduck_doc(src, filename := true) for multiple documents')
         -- match IS VALIDATED HERE, NOT IN THE PREDICATE BELOW, so an unknown mode is
         -- refused even for a document with no headings at all. In the predicate the CASE
         -- is only evaluated per heading row, so a typo'd mode on a heading-less document
         -- would have returned 0 rows and read as "no such section" -- the silent-wrong
         -- answer this guard exists to prevent. `match IS NULL` is tested separately
         -- because lower(NULL) NOT IN (...) is NULL, not TRUE, and would fall through.
         WHEN match IS NULL OR lower(match) NOT IN ('exact', 'contains', 'glob')
         THEN error('panduck: doc_section match must be exact, contains or glob; ' ||
                    coalesce(match, '<NULL>') || ' is not one of them')
         -- The RESOLVED path, not src::VARCHAR: a single-element list would otherwise
         -- stringify to '[path]' and fail to open. Resolving also normalises the three
         -- spellings of one document -- plain path, one-match glob, one-element list -- to
         -- the identical string, measured.
         ELSE panduck_source_list(src)[1] END, format := format,
    expand_embedded := expand_embedded)),)SQL";

//! The list head. The one guard the path head carries that still applies is the `match`
//! check; a list is already one value, so there is no source to count.
static const std::string DOC_SECTION_BLOCKS_HEAD = R"SQL(
WITH lst AS MATERIALIZED (SELECT CASE
         -- Validated before the span, for the reason given in DOC_SECTION_PATH_HEAD: in the
         -- predicate a typo'd mode on a list with no headings would read as "no such section".
         WHEN match IS NULL OR lower(match) NOT IN ('exact', 'contains', 'glob')
         THEN error('panduck: doc_section_blocks match must be exact, contains or glob; ' ||
                    coalesce(match, '<NULL>') || ' is not one of them')
         ELSE blocks END AS blocks_in),
-- POSITION IS THE KEY, the block's own element_order is the answer. See DOC_SECTION_PATH_HEAD.
b AS MATERIALIZED (SELECT x.kind, x.element_type, x.content, x.level, x.encoding, x.attributes,
                          (i - 1)::INTEGER AS element_order, x.element_order AS src_order, '' AS fn
                   FROM (SELECT unnest(blocks_in) AS x, generate_subscripts(blocks_in, 1) AS i
                         FROM lst)),)SQL";

//! THE BODY SHARED BY BOTH HEADS. It defines `body`, the blocks that are not metadata, and
//! is used by both doc_section heads and both doc_search_sections heads.
static const std::string DOC_BODY_CTE = R"SQL(
-- METADATA IS NEVER BODY (#54). A document's metadata arrives as a value tree -- `author` is a
-- kind='value' row whose TEXT sits in a kind='inline' child -- or as one block/metadata row
-- (markdown frontmatter). Readers append the value rows after the body, so segmenting by
-- element_order alone put them inside the LAST section, and a search for an author's name
-- returned that section: constructs.docx gave 38 rows for 'Test Author'.
--
-- THE RULE IS A PROPERTY OF A SUBTREE, not of a row (duck_block_utils, #54). A value or metadata
-- row is a ROOT, and it and every following row with a GREATER level is not body; the subtree
-- ends at the next row whose level is at or above the root's. Spec 1.3's IsBody(kind,
-- element_type) is per row and calls those inline leaves body, so it cannot be the test.
--
-- THIS STAYS A NATIVE WALK. duck_block_utils 1.4 provides the same rule as duck_blocks_body(blocks),
-- but calling it here would make this macro fail for anyone who installed panduck alone -- the
-- vendored header carries constants, not that function. test/sql/doc_body_parity.test compares
-- the two encodings wherever both are installed.
--
-- NOT O(roots x rows) (#76). A root's span ends at the next row at or above its level: one
-- windowed min over the rows per DISTINCT root level (a handful). A row is inside a span when the
-- running max of the span ends opened at or before it exceeds its own element_order -- one window,
-- because a range NOT EXISTS over the spans was itself superlinear.
--
-- NOT AN ASOF JOIN, though ASOF is faster over a table the planner can size. DuckDB cannot estimate
-- read_panduck_doc's output, and below asof_loop_join_threshold (64 on 1.5.5) it plans an ASOF as a
-- nested loop: roots x rows again. Measured through an unestimable source, dense value roots in
-- 80,001 rows: ASOF 1.42 s, this window 0.076 s (main's walk: 10.97 s). duckeye hit the same
-- fallback. Every join below is an equality, or a cross product with the distinct root levels, so
-- no plan depends on an estimate. element_order is unique within one document; the joins rely on it.
--
-- `body` IS MATERIALIZED for the reason documented on doc_search_sections: re-reading this
-- document through several CTE references is the shape that returned zero rows on DuckDB v2.0.
eod AS (SELECT fn, coalesce(max(element_order), 0) + 1 AS o FROM b GROUP BY fn),
meta_roots AS (SELECT fn AS r_f, element_order AS r_o, coalesce(level, 1) AS r_l
               FROM b WHERE kind = 'value' OR element_type = 'metadata'),
meta_next AS (SELECT l.r_l, n.element_order AS r_o,
                     min(CASE WHEN coalesce(n.level, 1) <= l.r_l THEN n.element_order END)
                       OVER (PARTITION BY l.r_f, l.r_l ORDER BY n.element_order
                             ROWS BETWEEN 1 FOLLOWING AND UNBOUNDED FOLLOWING) AS nx
              FROM (SELECT DISTINCT r_f, r_l FROM meta_roots) l JOIN b n ON n.fn = l.r_f),
meta_spans AS (SELECT r.r_o AS m_s, coalesce(x.nx, e.o) AS m_e
               FROM meta_roots r JOIN meta_next x USING (r_l, r_o) JOIN eod e ON e.fn = r.r_f),
body AS MATERIALIZED (SELECT b.* FROM b LEFT JOIN meta_spans s ON s.m_s = b.element_order
         QUALIFY coalesce(max(s.m_e) OVER (ORDER BY b.element_order ROWS UNBOUNDED PRECEDING),
                          b.element_order) <= b.element_order),)SQL";

static const std::string DOC_SECTION_CORE = DOC_BODY_CTE + R"SQL(
-- ONE PAST THE LAST BLOCK, so an open-ended span (a section with no following heading at
-- its level or above) gets a real number instead of NULL: `eod`, in the body text above, has it
-- once per file. The NULL end is what forced the old body's `... OR (SELECT o FROM stop) IS NULL`
-- and it does not survive contact with containment comparison, where NULL >= NULL is NULL rather
-- than true.
hits AS (SELECT fn, element_order AS o,
                coalesce(try_cast(attributes['heading_level'] AS INTEGER), 1) AS lvl,
                row_number() OVER (PARTITION BY fn ORDER BY element_order) AS rn
         FROM body
         WHERE element_type = 'heading'
           AND CASE lower(match)
                 WHEN 'contains'
                   -- ESCAPE '\' matches duckeye's -S exactly, so delegating is not a
                   -- behaviour change for its users. It also means % and _ in the pattern
                   -- are LIVE WILDCARDS; that is the documented contract, and the escape
                   -- character is what makes a literal one reachable.
                   --
                   -- THE ID ARM STAYS WHOLE-STRING. An id is a slug the caller either has
                   -- or does not, so a substring of one is not a meaningful request -- and
                   -- 'alpha' would otherwise match the id 'alpha-one' as well as the title,
                   -- widening the result for a reason the caller could not see.
                   THEN (content ILIKE '%' || section || '%' ESCAPE '\'
                         OR attributes['id'] = section)
                 -- GLOB (#163) is contains with duckeye's pattern language. The id arm is
                 -- whole and RAW, as in the other modes: duckeye compares the id with the
                 -- ESCAPED pattern, which its own docs call probably a bug, and no
                 -- duckeye parity case depends on it (measured: no pattern containing
                 -- \ % _ * ? equals a fixture id).
                 WHEN 'glob'
                   THEN (content ILIKE '%' || panduck_glob_like(section) || '%' ESCAPE '\'
                         OR attributes['id'] = section)
                 ELSE (content = section OR attributes['id'] = section)
               END),
-- EXACT KEEPS TAKING ONLY THE FIRST MATCH. Two headings can share a title, and exact mode
-- returned just the first before this change; rn = 1 preserves that rather than quietly
-- turning a duplicated title into two spans. In a many-file call: the first match of EACH file.
h AS (SELECT fn, o, lvl FROM hits WHERE lower(match) IN ('contains', 'glob') OR rn = 1),
-- Each match's span ends at the nearest following heading of the SAME OR HIGHER level, so
-- a chapter carries its subsections. NOT A RANGE JOIN of each match with every later heading of its
-- file: with 20,000 matching headings in one file that pairs each match with each later one and ran out
-- of memory in 8 GB. It is one windowed min per DISTINCT matched level and file, as `meta_next` is: `nxt`
-- is the end a heading would have at that level, and a match reads its own row. The windows run over the
-- body headings only (`bh`), so they cost the headings of the file times the few levels in use.
--
-- A SPAN NEVER LEAVES ITS FILE. In a many-file call the keys run on from one file to the next, so the
-- next heading is looked for in the file of the match (the window partitions by fn), and an open end is
-- that file's own end. For one file, fn is one constant.
bh AS (SELECT fn, element_order AS o, coalesce(try_cast(attributes['heading_level'] AS INTEGER), 1) AS lvl
       FROM body WHERE element_type = 'heading'),
nxt AS (SELECT l.fn, l.lvl AS h_l, n.o,
               min(CASE WHEN n.lvl <= l.lvl THEN n.o END)
                 OVER (PARTITION BY l.fn, l.lvl ORDER BY n.o ROWS BETWEEN 1 FOLLOWING AND UNBOUNDED FOLLOWING) AS nx
        FROM (SELECT DISTINCT fn, lvl FROM h) l JOIN bh n ON n.fn = l.fn),
spans AS (SELECT h.o AS s_o, coalesce(x.nx, e.o) AS e_o
          FROM h JOIN nxt x ON x.fn = h.fn AND x.h_l = h.lvl AND x.o = h.o
                 JOIN eod e ON e.fn = h.fn),
-- DROP A SPAN CONTAINED BY ANOTHER MATCHED SPAN. The test is "contained by", not
-- "overlaps": two matches at the same level are disjoint and BOTH must survive. A span is dropped when
-- the running maximum of the ENDS of the spans that start before it is at or past its own end -- one
-- window, in place of a self join of the spans. element_order is unique per block, so no two spans
-- share a start. Across files nothing is dropped by mistake: a span ends at or before the first key of
-- the next file, and the next file's spans start there or later.
keep AS (SELECT s_o, e_o FROM (SELECT s_o, e_o,
                                      max(e_o) OVER (ORDER BY s_o ROWS BETWEEN UNBOUNDED PRECEDING AND 1 PRECEDING) AS pm
                               FROM spans)
         WHERE pm IS NULL OR pm < e_o)
)SQL";
//! The closing SELECT is the one part the one-file and the many-file call do not share. `src_order` is
//! the number each file shows; `element_order` is the key, unique over all files in a many-file call.
static const std::string DOC_SECTION_TAIL = R"SQL(
FROM body b
-- A block is inside a kept span when the running maximum of the ends of the kept spans that start at or
-- before it is past it. The kept spans are disjoint, so only the last one that started can reach it, and
-- each block is emitted at most once. The join is an equality on the start: one row per block.
LEFT JOIN keep k ON k.s_o = b.element_order
QUALIFY coalesce(max(k.e_o) OVER (ORDER BY b.element_order ROWS UNBOUNDED PRECEDING), 0) > b.element_order
ORDER BY b.element_order
)SQL";
//! The many-file head: all files read once, numbered file by file. `fn` is the file, `element_order` the
//! key (unique over all files), `src_order` the number the file shows.
static const std::string DOC_MANY_HEAD = R"SQL(
WITH r AS MATERIALIZED (SELECT *, row_number() OVER (ORDER BY filename, element_order) - 1 AS k
                        FROM query(panduck_doc_once_sql(srcs, format, expand_embedded))),
b AS MATERIALIZED (SELECT kind, element_type, content, level, encoding, attributes,
                          k::BIGINT AS element_order, element_order AS src_order, filename AS fn FROM r),)SQL";
static const std::string DOC_ONE_COLS = R"SQL(
-- src_order, not element_order: the head's key is not always the block's own number.
SELECT b.kind, b.element_type, b.content, b.level, b.encoding, b.attributes, b.src_order AS element_order)SQL";
static const std::string DOC_MANY_COLS = R"SQL(
SELECT b.fn AS filename, b.kind, b.element_type, b.content, b.level, b.encoding, b.attributes,
       b.src_order AS element_order)SQL";
//! The same for doc_search_sections, whose closing SELECT reads the alias `t`.
static const std::string DOC_MANY_COLS_T = R"SQL(
SELECT t.fn AS filename, t.kind, t.element_type, t.content, t.level, t.encoding, t.attributes,
       t.src_order AS element_order)SQL";

// The strings above are complete before these are initialised: one translation unit
// initialises in definition order, and every DefaultTableMacro below points into one.
static const std::string DOC_SECTION_SPAN = DOC_SECTION_CORE + DOC_ONE_COLS + DOC_SECTION_TAIL;
static const std::string DOC_SECTION_SQL = DOC_SECTION_PATH_HEAD + DOC_SECTION_SPAN;
static const std::string DOC_SECTION_BLOCKS_SQL = DOC_SECTION_BLOCKS_HEAD + DOC_SECTION_SPAN;
static const std::string DOC_SECTION_MANY_SQL = DOC_MANY_HEAD + DOC_SECTION_CORE + DOC_MANY_COLS + DOC_SECTION_TAIL;

//! The one-document macro: what doc_section was before `filename`. doc_section calls it, once for
//! the default call and once per file for filename := true.
const DefaultTableMacro DOC_SECTION_ONE_MACRO = {
    DEFAULT_SCHEMA,
    "panduck_doc_section_one",
    {"src", "section", nullptr},
    {{"format", "'auto'"}, {"match", "'exact'"}, {"expand_embedded", "false"}, {nullptr, nullptr}},
    DOC_SECTION_SQL.c_str()};

//! The many-file call of doc_section: ONE read of all files. The head numbers the rows of all files in one
//! run (file by file) so the span code, written for one file, finds a section's end by its key; `fn`
//! keeps a section, a first match and a metadata subtree inside their own file. The key is not shown:
//! each file shows its own element_order.
const DefaultTableMacro DOC_SECTION_MANY_MACRO = {DEFAULT_SCHEMA,
                                                  "panduck_doc_section_many",
                                                  {"srcs", "section", "format", "match", "expand_embedded", nullptr},
                                                  {{nullptr, nullptr}},
                                                  DOC_SECTION_MANY_SQL.c_str()};

const DefaultTableMacro DOC_SECTION_MACRO = {DEFAULT_SCHEMA,
                                             "doc_section",
                                             {"src", "section", nullptr},
                                             {{"format", "'auto'"},
                                              {"match", "'exact'"},
                                              {"expand_embedded", "false"},
                                              {"filename", "false"},
                                              {nullptr, nullptr}},
                                             R"SQL(
SELECT * FROM query(
    CASE WHEN filename IS NULL
    THEN error('panduck: cannot use NULL as argument for "filename"')
    WHEN filename
    -- ONE READ OF ALL FILES: see panduck_doc_section_many. The errors keep the text of the one-file call.
    THEN CASE WHEN list_bool_or(list_transform(panduck_source_list(src), lambda p: p IS NULL))
              THEN error('panduck: a multi-document source contains a NULL path')
              WHEN match IS NULL OR lower(match) NOT IN ('exact', 'contains', 'glob')
              THEN error('panduck: doc_section match must be exact, contains or glob; ' ||
                         coalesce(match, '<NULL>') || ' is not one of them')
              WHEN format IS NULL
              THEN error('panduck: cannot use NULL as argument for "format"')
              ELSE 'SELECT * FROM panduck_doc_section_many(' || panduck_src_lit(src) || ', ' || panduck_lit(section) ||
                   ', ' || panduck_lit(format) || ', ' || panduck_lit(match) || ', ' ||
                   panduck_bool_lit(expand_embedded) || ')'
         END
    ELSE 'SELECT * FROM panduck_doc_section_one(' || panduck_src_lit(src) || ', ' || panduck_lit(section) ||
             ', format := ' || panduck_lit(format) || ', match := ' || panduck_lit(match) ||
             ', expand_embedded := ' || panduck_bool_lit(expand_embedded) || ')'
    END
)
)SQL"};

const DefaultTableMacro DOC_SECTION_BLOCKS_MACRO = {DEFAULT_SCHEMA,
                                                    "doc_section_blocks",
                                                    {"blocks", "section", nullptr},
                                                    {{"match", "'exact'"}, {nullptr, nullptr}},
                                                    DOC_SECTION_BLOCKS_SQL.c_str()};

//! doc_search_sections -- FIND THE SECTION BY ITS CONTENT, not by its heading.
//!
//! duckeye's -s. The difference from doc_section is the bound: a span here
//! stops at the next heading of ANY level, where doc_section stops at the next
//! heading of the same or higher level. That is what "innermost" means -- a
//! match inside a subsection returns the subsection, not the chapter that
//! contains it and all its siblings.
//!
//! THE TWO CASES duckeye NAMED AS "both of which I got wrong before fixing
//! them":
//!   - content BEFORE the first heading is a section; otherwise a preamble
//!   belongs to no
//!     heading and is unreachable by any query.
//!   - a document with NO headings at all is one section covering everything,
//!   so a matching
//!     document returns its content rather than nothing.
//! Both fall out of the running max() below instead of needing their own arms:
//! a block before the first heading has no preceding heading, so its segment
//! key is NULL, and in a document without headings every block takes that same
//! NULL key.
//! The path head. Its MATERIALIZED is load-bearing, which the comment inside says why.
static const std::string DOC_SEARCH_PATH_HEAD = R"SQL(
-- MATERIALIZED IS LOAD-BEARING ON DuckDB v2.0, and it is not a performance hint.
--
-- `b` wraps read_panduck_doc and is scanned TWICE below -- once through `t` into `segs`,
-- once through `t` into the final projection. On v2.0 that combination returns ZERO ROWS
-- for every pattern, including the empty one that must return the whole document:
--
--     doc_search_sections(f, '')           v1.5.5: 9    v2.0: 0
--     doc_search_sections(f, 'alpha body') v1.5.5: 2    v2.0: 0
--
-- BISECTED, not guessed. Every component is correct on v2.0 in isolation: the read itself,
-- the window that assigns `seg`, the GROUP BY, string_agg with FILTER, ILIKE ... ESCAPE
-- (case-insensitively, on the real segment text), and EXISTS with IS NOT DISTINCT FROM.
-- Rewriting the EXISTS as a JOIN or an IN does not help. What decides it is HOW MANY
-- DISTINCT COLUMNS OF `t` the final projection touches: six is correct, seven is empty --
-- and seven plus `seg` in the predicate is every column `b` has. A user-defined macro with
-- this identical body fails the same way, so it is not the DefaultTableMacro path; and the
-- same shape over a base table instead of read_panduck_doc does NOT fail, so it needs the
-- table function.
--
-- Verified against a local build of duckdb v2.0-cyanoptera (e646dd0ccd): doc_search.test
-- goes 0 -> 98 assertions passing, and the whole suite passes on v2.0 with this one word.
-- Harmless on v1.5.5, which is correct with or without it.
--
-- Found by the registry's test_against_latest job, which exists because the descriptor sets
-- ref_next -- without it that job skips prerelease validation and passes green having never
-- looked.
WITH b AS MATERIALIZED (SELECT *, element_order AS src_order, '' AS fn FROM read_panduck_doc(
    -- Same single-document guard, and for the same reason as doc_section: element_order
    -- restarts per document, so a glob interleaves two documents at the same values and
    -- every segment boundary below is computed across the seam.
    CASE WHEN len(panduck_source_list(src)) > 1
         THEN error('panduck: doc_search_sections takes a single document; element_order '
                    'restarts per document, so a glob or list interleaves them. Use '
                    'read_panduck_doc(src, filename := true) for multiple documents')
         -- `match` is checked here, before the span, as doc_section checks it. 'exact'
         -- is refused rather than accepted: the pattern is matched against a section's
         -- whole flattened TEXT, so an exact compare would ask whether a section is
         -- nothing but the pattern, which is not a search.
         WHEN match IS NULL OR lower(match) NOT IN ('contains', 'glob')
         THEN error('panduck: doc_search_sections match must be contains or glob; ' ||
                    coalesce(match, '<NULL>') || ' is not one of them')
         ELSE panduck_source_list(src)[1] END, format := format,
    expand_embedded := expand_embedded)),)SQL";

//! The list head: the same as doc_section_blocks' head.
static const std::string DOC_SEARCH_BLOCKS_HEAD = R"SQL(
WITH lst AS MATERIALIZED (SELECT CASE
         WHEN match IS NULL OR lower(match) NOT IN ('contains', 'glob')
         THEN error('panduck: doc_search_sections_blocks match must be contains or glob; ' ||
                    coalesce(match, '<NULL>') || ' is not one of them')
         ELSE blocks END AS blocks_in),
b AS MATERIALIZED (SELECT x.kind, x.element_type, x.content, x.level, x.encoding, x.attributes,
                          (i - 1)::INTEGER AS element_order, x.element_order AS src_order, '' AS fn
                   FROM (SELECT unnest(blocks_in) AS x, generate_subscripts(blocks_in, 1) AS i
                         FROM lst)),)SQL";

static const std::string DOC_SEARCH_CORE = DOC_BODY_CTE + R"SQL(
-- SEGMENT KEY = the element_order of the nearest heading at or before this block, NULL for
-- anything before the first one. Every heading opens a segment regardless of level, which
-- is precisely "stops at the next heading of ANY level".
t AS (SELECT *, max(CASE WHEN element_type = 'heading' THEN element_order END)
                    OVER (PARTITION BY fn ORDER BY element_order ROWS UNBOUNDED PRECEDING) AS seg
      FROM body),
-- The section's FLATTENED text: every block's content joined in order, so a phrase that
-- straddles two blocks still selects the section. The heading's own text is part of the
-- section it opens, so searching a title finds that section without pulling in the
-- subsections doc_section would carry along.
--
-- A BLOCK WITH NO CONTENT CONTRIBUTES NO SEPARATOR. The FILTER is the point of this CTE and
-- not a tidy-up: an `hr`, an empty list_item, a bare link and an image all carry NULL
-- content, and flattening one as '' still earns it a separator. `# H / alpha / --- / beta`
-- then flattens to "H alpha  beta" -- TWO spaces -- and the obvious query
-- doc_search_sections(doc, 'alpha beta') returns nothing. README.md alone has 81 such
-- blocks out of 696 (hr, list, list_item, link, bold, paragraph), so this is the ordinary
-- shape of a document, not an edge case.
--
-- The doubled space is an artifact of the join; nothing in the source produced it, and a
-- caller would have to know which INVISIBLE blocks sit between two visible ones to predict
-- whether their phrase matches -- precisely the knowledge reading a document should save
-- them. The flattened text should contain what the document contains.
--
-- The alternative reading -- that a semantic break SHOULD stop a phrase matching across it
-- -- is defensible, but then it wants a real separator with a defined meaning, not a
-- doubled space that appears only when a block happens to be empty.
--
-- '' is filtered alongside NULL: the same non-contribution wearing a different type.
--
-- Found by duckeye against its own -s, on a CONSTRUCTED case, after twelve patterns on a
-- real 696-block document agreed exactly -- including two that returned all 696. None of
-- those twelve straddled a contentless block, and no number of further patterns on that
-- document would have found it.
-- coalesce TO '' BECAUSE EMPTY TEXT AND ABSENT TEXT ARE DIFFERENT TO ILIKE. A segment whose
-- blocks are ALL contentless -- a document opening with an `hr` before its first heading --
-- aggregates to NULL once the FILTER above drops every row, and `NULL ILIKE '%%'` is NULL,
-- not true. The segment then vanished from the empty-pattern result, which is supposed to be
-- the whole document. '' matches '%%' and no real pattern, which is exactly the wanted
-- behaviour: the segment exists, and it has nothing to find.
--
-- This was introduced BY the FILTER directly above and caught by the partition invariant
-- rather than by any worked example: one flattening fix opened another bug one CTE away.
segs AS (SELECT fn, seg, coalesce(string_agg(content, ' ' ORDER BY element_order)
                                FILTER (WHERE content IS NOT NULL AND content <> ''), '') AS txt
         FROM t GROUP BY fn, seg),
-- contains (the default, unchanged) passes the pattern through, so % and _ are live; glob
-- translates it first (#163).
m AS (SELECT fn, seg FROM segs
      WHERE txt ILIKE '%' || CASE WHEN lower(match) = 'glob' THEN panduck_glob_like(pattern) ELSE pattern END
                      || '%' ESCAPE '\')
)SQL";
static const std::string DOC_SEARCH_TAIL = R"SQL(
FROM t
-- IS NOT DISTINCT FROM, not `=`: the preamble and the no-headings document both key on
-- NULL, and `NULL = NULL` would drop exactly the two cases this function exists to cover.
-- The file is compared too: each file has its own preamble, and its own NULL key.
WHERE EXISTS (SELECT 1 FROM m WHERE m.fn = t.fn AND m.seg IS NOT DISTINCT FROM t.seg)
ORDER BY t.element_order
)SQL";
static const std::string DOC_SEARCH_SPAN = DOC_SEARCH_CORE + std::string(R"SQL(
-- src_order, not element_order: see DOC_SECTION_PATH_HEAD.
SELECT t.kind, t.element_type, t.content, t.level, t.encoding, t.attributes, t.src_order AS element_order)SQL") +
                                           DOC_SEARCH_TAIL;

static const std::string DOC_SEARCH_SECTIONS_SQL = DOC_SEARCH_PATH_HEAD + DOC_SEARCH_SPAN;
static const std::string DOC_SEARCH_SECTIONS_BLOCKS_SQL = DOC_SEARCH_BLOCKS_HEAD + DOC_SEARCH_SPAN;
static const std::string DOC_SEARCH_SECTIONS_MANY_SQL =
    DOC_MANY_HEAD + DOC_SEARCH_CORE + DOC_MANY_COLS_T + DOC_SEARCH_TAIL;

//! The one-document macro: what doc_search_sections was before `filename`.
const DefaultTableMacro DOC_SEARCH_SECTIONS_ONE_MACRO = {
    DEFAULT_SCHEMA,
    "panduck_doc_search_sections_one",
    {"src", "pattern", nullptr},
    {{"format", "'auto'"}, {"match", "'contains'"}, {"expand_embedded", "false"}, {nullptr, nullptr}},
    DOC_SEARCH_SECTIONS_SQL.c_str()};

//! The many-file call of doc_search_sections: one read, see DOC_SECTION_MANY_MACRO.
const DefaultTableMacro DOC_SEARCH_SECTIONS_MANY_MACRO = {
    DEFAULT_SCHEMA,
    "panduck_doc_search_sections_many",
    {"srcs", "pattern", "format", "match", "expand_embedded", nullptr},
    {{nullptr, nullptr}},
    DOC_SEARCH_SECTIONS_MANY_SQL.c_str()};

const DefaultTableMacro DOC_SEARCH_SECTIONS_MACRO = {DEFAULT_SCHEMA,
                                                     "doc_search_sections",
                                                     {"src", "pattern", nullptr},
                                                     {{"format", "'auto'"},
                                                      {"match", "'contains'"},
                                                      {"expand_embedded", "false"},
                                                      {"filename", "false"},
                                                      {nullptr, nullptr}},
                                                     R"SQL(
SELECT * FROM query(
    CASE WHEN filename IS NULL
    THEN error('panduck: cannot use NULL as argument for "filename"')
    WHEN filename
    THEN CASE WHEN list_bool_or(list_transform(panduck_source_list(src), lambda p: p IS NULL))
              THEN error('panduck: a multi-document source contains a NULL path')
              WHEN match IS NULL OR lower(match) NOT IN ('contains', 'glob')
              THEN error('panduck: doc_search_sections match must be contains or glob; ' ||
                         coalesce(match, '<NULL>') || ' is not one of them')
              WHEN format IS NULL
              THEN error('panduck: cannot use NULL as argument for "format"')
              ELSE 'SELECT * FROM panduck_doc_search_sections_many(' || panduck_src_lit(src) || ', ' ||
                   panduck_lit(pattern) || ', ' || panduck_lit(format) || ', ' || panduck_lit(match) || ', ' ||
                   panduck_bool_lit(expand_embedded) || ')'
         END
    ELSE 'SELECT * FROM panduck_doc_search_sections_one(' || panduck_src_lit(src) || ', ' || panduck_lit(pattern) ||
             ', format := ' || panduck_lit(format) || ', match := ' || panduck_lit(match) ||
             ', expand_embedded := ' || panduck_bool_lit(expand_embedded) || ')'
    END
)
)SQL"};

const DefaultTableMacro DOC_SEARCH_SECTIONS_BLOCKS_MACRO = {DEFAULT_SCHEMA,
                                                            "doc_search_sections_blocks",
                                                            {"blocks", "pattern", nullptr},
                                                            {{"match", "'contains'"}, {nullptr, nullptr}},
                                                            DOC_SEARCH_SECTIONS_BLOCKS_SQL.c_str()};

//! doc_links, doc_images, doc_code_blocks -- what a document links to, shows and quotes.
//!
//! Each reads through read_panduck_doc with filename := true, so a path, a glob and a list
//! all work, and `filename` is the first column. The ATTACH `links`, `images` and `code`
//! views call these, so the logic exists once. The ATTACH views keep their released column
//! names (`address`, `alt`, `content`).
//!
//! LINK TEXT IS NOT ALWAYS IN THE LINK ROW. For [**bold** link](u1), and for
//! <a href="u1"><b>bold</b> link</a>, the `link` row has NULL content and the words sit in
//! the inline rows under it, one level deeper (`bold`, then `text`). The link's own content
//! is used when it has some; else the content of the rows under it, in order. A row is
//! under a link while every row since the link is deeper than the link: `c` is the nearest
//! link above a row, `cl` its level, and `ml` the running minimum level since `c`. That is
//! three window passes. A range self-join (rows between a link and the next row at its
//! level) grows faster than the input; this does not. An image under a link adds no words.
const DefaultTableMacro DOC_LINKS_MACRO = {DEFAULT_SCHEMA,
                                           "doc_links",
                                           {"src", nullptr},
                                           {{"format", "'auto'"}, {"expand_embedded", "false"}, {nullptr, nullptr}},
                                           R"SQL(
WITH b AS (
    SELECT filename, element_order, element_type, level, content, attributes
    FROM query(panduck_doc_once_sql(src, format, expand_embedded))
),
l AS (
    SELECT *,
           last_value(CASE WHEN element_type = 'link' THEN element_order END IGNORE NULLS) OVER w AS c,
           last_value(CASE WHEN element_type = 'link' THEN level END IGNORE NULLS) OVER w AS cl
    FROM b WINDOW w AS (PARTITION BY filename ORDER BY element_order)
),
m AS (
    SELECT *, min(CASE WHEN element_order > c THEN level END)
                  OVER (PARTITION BY filename, c ORDER BY element_order) AS ml
    FROM l WHERE c IS NOT NULL
),
t AS (
    SELECT filename, c, string_agg(content, '' ORDER BY element_order) AS text
    FROM m
    WHERE element_order > c AND ml > cl AND element_type <> 'image' AND content IS NOT NULL
    GROUP BY filename, c
)
SELECT b.filename, coalesce(b.content, nullif(t.text, '')) AS text, b.attributes['href'] AS url,
       b.attributes['title'] AS title, b.element_order
FROM b LEFT JOIN t ON t.filename = b.filename AND t.c = b.element_order
WHERE b.element_type = 'link'
ORDER BY b.filename, b.element_order
)SQL"};

//! alt_text is the image row's content, else its `alt` attribute: html fills both, rst
//! fills the content, and a reader may fill only the attribute.
const DefaultTableMacro DOC_IMAGES_MACRO = {DEFAULT_SCHEMA,
                                            "doc_images",
                                            {"src", nullptr},
                                            {{"format", "'auto'"}, {"expand_embedded", "false"}, {nullptr, nullptr}},
                                            R"SQL(
SELECT filename, coalesce(content, attributes['alt']) AS alt_text, attributes['src'] AS url,
       attributes['title'] AS title, element_order
FROM query(panduck_doc_once_sql(src, format, expand_embedded))
WHERE element_type = 'image'
ORDER BY filename, element_order
)SQL"};

//! Code BLOCKS only: an inline code run is not a block. `language` is the `language`
//! attribute and nothing else: docx gives the class `source-code`, a style name. `section`
//! is the FULL TITLE of the nearest heading above the block, any level, NULL before the
//! first heading, '' under an empty heading, and it equals the title doc_toc gives that heading. A heading with inline
//! formatting (`## The **bold** title`, or a link or inline code in it) has NULL content in
//! some readers, and its words sit in the inline rows under it. So the title is the
//! heading's own content, else the content of those inline rows, in order. `bo` is the
//! nearest block row above a row; the inline rows whose `bo` is a heading are its title.
//! That is two window passes and one join on the heading, and no range self-join.
const DefaultTableMacro DOC_CODE_BLOCKS_MACRO = {
    DEFAULT_SCHEMA,
    "doc_code_blocks",
    {"src", nullptr},
    {{"format", "'auto'"}, {"expand_embedded", "false"}, {nullptr, nullptr}},
    R"SQL(
WITH b AS (
    SELECT filename, element_order, element_type, kind, content, attributes,
           last_value(CASE WHEN kind = 'block' THEN element_order END IGNORE NULLS)
               OVER w AS bo,
           last_value(CASE WHEN element_type = 'heading' AND kind = 'block' THEN element_order END IGNORE NULLS)
               OVER w AS ho
    FROM query(panduck_doc_once_sql(src, format, expand_embedded))
    WINDOW w AS (PARTITION BY filename ORDER BY element_order)
),
t AS (
    SELECT filename, bo AS ho, string_agg(content, '' ORDER BY element_order) AS words
    FROM b
    WHERE kind = 'inline' AND content IS NOT NULL
    GROUP BY filename, bo
)
SELECT b.filename, b.attributes['language'] AS language, b.content AS code, b.element_order,
       CASE WHEN b.ho IS NULL THEN NULL ELSE coalesce(h.content, nullif(t.words, ''), '') END AS section
FROM b
LEFT JOIN b h ON h.filename = b.filename AND h.element_order = b.ho
LEFT JOIN t ON t.filename = b.filename AND t.ho = b.ho
WHERE b.element_type = 'code' AND b.kind = 'block'
ORDER BY b.filename, b.element_order
)SQL"};

//! doc_metadata -- the keys a document carries: one row per key, `filename` first.
//! Two arms, because readers keep keys in two shapes.
//!  1. VALUE ROWS (html, epub, docx, odt, org, tex): a `value` row with a `key` attribute.
//!     The value is the row's own content, else the text of the inline rows under it: those
//!     whose nearest preceding row is the key row, or a `value` row without a key (the
//!     `inlines` wrapper that tex and docx put between). One window pass, as doc_stats does it;
//!     the old rule (rows one level deeper, up to the next row at the same or a lower level)
//!     held a partition to the end of the document and grew faster than the input.
//!  2. A `metadata` BLOCK of YAML text (markdown frontmatter, yaml files): the top-level
//!     `key: value` lines. NESTED KEYS ARE NOT SPLIT: `author:` followed by an indented map
//!     is one key with an empty value, and the keys under it are not rows. A pair of quotes
//!     around a value is removed.
//! `element_order` is the row of the value, or the metadata block for arm 2 (all keys of one
//! block share it: the rows of a block come in line order).
const DefaultTableMacro DOC_METADATA_MACRO = {DEFAULT_SCHEMA,
                                              "doc_metadata",
                                              {"src", nullptr},
                                              {{"format", "'auto'"}, {"expand_embedded", "false"}, {nullptr, nullptr}},
                                              R"SQL(
WITH b AS (
    SELECT filename, element_order, element_type, kind, encoding, content, attributes,
           last_value(CASE WHEN kind <> 'inline' AND NOT (kind = 'value' AND attributes['key'] IS NULL)
                           THEN element_order END IGNORE NULLS) OVER w AS bo
    FROM query(panduck_doc_once_sql(src, format, expand_embedded))
    WINDOW w AS (PARTITION BY filename ORDER BY element_order)
),
t AS (
    SELECT filename, bo, string_agg(content, '' ORDER BY element_order) AS text
    FROM b
    WHERE kind = 'inline' AND content IS NOT NULL
    GROUP BY filename, bo
),
v AS (
    SELECT b.filename, b.attributes['key'] AS key, coalesce(b.content, t.text) AS value, b.element_order, 0 AS ln
    FROM b LEFT JOIN t ON t.filename = b.filename AND t.bo = b.element_order
    WHERE b.kind = 'value' AND b.attributes['key'] IS NOT NULL
),
yl AS (
    SELECT filename, element_order, ln, rtrim(line, chr(13)) AS line
    FROM (SELECT filename, element_order, unnest(parts) AS line, unnest(generate_series(1, len(parts))) AS ln
          -- A byte order mark is not part of the first key; a line ends with CRLF, CR or LF.
          FROM (SELECT filename, element_order,
                       string_split_regex(CASE WHEN starts_with(content, chr(65279)) THEN substr(content, 2)
                                               ELSE content END, '\r\n|\r|\n') AS parts
                FROM b
                WHERE element_type = 'metadata' AND encoding = 'yaml' AND NOT regexp_matches(content, '^\s*[{\[]')))
    WHERE NOT regexp_matches(line, '^(-(\s|$)|---|\.\.\.)')
),
yk AS (
    SELECT filename, element_order, ln, line,
           CASE WHEN regexp_matches(line, '^"((?:[^"\\]|\\.)*)"[ \t]*:(?:[ \t]+(.*))?$')
                THEN regexp_extract(line, '^"((?:[^"\\]|\\.)*)"[ \t]*:(?:[ \t]+(.*))?$', ['k', 'v'])
                WHEN regexp_matches(line, '^''((?:[^'']|'''')*)''[ \t]*:(?:[ \t]+(.*))?$')
                THEN regexp_extract(line, '^''((?:[^'']|'''')*)''[ \t]*:(?:[ \t]+(.*))?$', ['k', 'v'])
                WHEN regexp_matches(line, '^((?:[^\s#''"\[\]{}&*!|>%@`,?\-]|-[^\s\-])[^\n]*?)[ \t]*:(?:[ \t]+(.*))?$')
                THEN regexp_extract(line, '^((?:[^\s#''"\[\]{}&*!|>%@`,?\-]|-[^\s\-])[^\n]*?)[ \t]*:(?:[ \t]+(.*))?$', ['k', 'v'])
           END AS kv
    FROM yl
),
y AS (
    -- In single quotes, two quotes are one quote (YAML); in double quotes a quote stays as it is.
    SELECT filename,
           CASE WHEN starts_with(line, '''') THEN replace(kv.k, '''''', '''') ELSE kv.k END AS key,
           CASE WHEN regexp_matches(trim(kv.v), '^''.*''$')
                THEN trim(replace(regexp_replace(trim(kv.v), '^''(.*)''$', '\1'), '''''', ''''))
                ELSE trim(regexp_replace(trim(kv.v), '^"(.*)"$', '\1')) END AS value,
           element_order, ln
    FROM yk WHERE kv IS NOT NULL
)
SELECT filename, key, value, element_order
FROM (SELECT * FROM v UNION ALL SELECT * FROM y)
ORDER BY filename, element_order, ln
)SQL"};

//! doc_stats -- one row per file, also for a file with no blocks (the row comes from the
//! expanded source list, not from the rows of the reader). All counts are
//! BIGINT. `text_word_count` counts the words of the TEXT, not of the source: the same
//! words duck_blocks_to_text gives (it was equal on 12 of 14 formats of one fixture; ipynb and
//! yaml differ). Headings, paragraphs, code, table cells and image alt text count; the
//! metadata block, the keys and values of the document (kind `value`) and `raw` blocks do
//! not. The inline rows of a block are joined before the words are counted, so `a**b**c`
//! is one word. `bo` is the nearest row that is not inline: a group is one block, or one
//! value row with its text. Plain aggregates with sum(flag::INT); count(*) FILTER ... OVER
//! was about 40 times slower.
const DefaultTableMacro DOC_STATS_MACRO = {DEFAULT_SCHEMA,
                                           "doc_stats",
                                           {"src", nullptr},
                                           {{"format", "'auto'"}, {"expand_embedded", "false"}, {nullptr, nullptr}},
                                           R"SQL(
WITH b AS (
    SELECT filename, element_order, element_type, kind, encoding, content,
           last_value(CASE WHEN kind <> 'inline' THEN element_order END IGNORE NULLS) OVER w AS bo,
           last_value(CASE WHEN kind <> 'inline' THEN kind END IGNORE NULLS) OVER w AS bk
    FROM query(panduck_doc_once_sql(src, format, expand_embedded))
    WINDOW w AS (PARTITION BY filename ORDER BY element_order)
),
w AS (
    SELECT filename, bo,
           len(list_filter(string_split_regex(trim(string_agg(
               CASE WHEN element_type = 'table' AND encoding = 'json'
                    THEN chr(10) || panduck_table_cells(content) || chr(10)
                    ELSE content END, '' ORDER BY element_order)), '\s+'), lambda x: x <> '')) AS n
    FROM b
    WHERE content IS NOT NULL AND element_type NOT IN ('metadata', 'raw') AND bk IS DISTINCT FROM 'value'
    GROUP BY filename, bo
),
f AS (SELECT unnest(list_distinct(panduck_source_list(src))) AS filename),
c AS (
    SELECT f.filename, count(b.element_order) AS block_count,
           coalesce(sum((b.element_type = 'heading')::INT), 0) AS heading_count,
           coalesce(sum((b.element_type = 'code' AND b.kind = 'block')::INT), 0) AS code_block_count,
           coalesce(sum((b.element_type = 'link')::INT), 0) AS link_count,
           coalesce(sum((b.element_type = 'image')::INT), 0) AS image_count,
           coalesce(sum((b.element_type = 'table')::INT), 0) AS table_count
    FROM f LEFT JOIN b USING (filename) GROUP BY f.filename
),
x AS (SELECT filename, sum(n) AS n FROM w GROUP BY filename)
SELECT c.filename, c.block_count::BIGINT AS block_count, c.heading_count::BIGINT AS heading_count,
       c.code_block_count::BIGINT AS code_block_count, c.link_count::BIGINT AS link_count,
       c.image_count::BIGINT AS image_count, c.table_count::BIGINT AS table_count,
       coalesce(x.n, 0)::BIGINT AS text_word_count
FROM c LEFT JOIN x USING (filename)
ORDER BY c.filename
)SQL"};

//! doc_sections -- one row per heading: ids and paths from duck_block_utils, and the span of the
//! section. TWO SPANS, TWO COLUMNS. `end_order` is the end of the section WITH its subsections: the
//! row before the next heading of the same or a higher level, else the last row of the file. It
//! equals the ATTACH `sections` view and doc_section. `content` (only with content := true) is the
//! section's OWN text: up to the next heading of any level, without the heading, '' when empty.
//!
//! `in_hd` marks the heading rows and the inline rows under them (a formatted heading carries its
//! words there). duck_blocks_sections_structs is fed only those: the whole list is far slower.
//! `end_order` has no range self-join, which grows faster than the input: `n` looks FORWARD
//! (a running minimum over the rows after this one, newest first) once per level, and a heading
//! picks the column of its own level. Levels 1 to 9 exist; a deeper heading ends at the next heading.
//! The default call builds no `content`: the text version is a separate query, chosen by the caller.
//! The arguments reach these two macros as a list literal, so each file is read once.
static const std::string DOC_SECTIONS_B_HEAD = R"SQL(
SELECT filename, element_order, element_type, kind, level, content, encoding, attributes,
       max(element_order) OVER (PARTITION BY filename) AS mx,
       (element_type = 'heading' OR (kind = 'inline' AND
           last_value(CASE WHEN kind <> 'inline' OR element_type = 'heading' THEN element_type END IGNORE NULLS)
               OVER w = 'heading')) AS in_hd)SQL";
static const std::string DOC_SECTIONS_B_HD = R"SQL(,
       last_value(CASE WHEN element_type = 'heading' THEN element_order END IGNORE NULLS) OVER w AS hd)SQL";
static const std::string DOC_SECTIONS_B_TAIL = R"SQL(
FROM query(panduck_doc_once_sql(srcs, format, expand_embedded))
WINDOW w AS (PARTITION BY filename ORDER BY element_order)
)SQL";
static const std::string DOC_SECTIONS_MID = R"SQL(
st AS (
    SELECT filename, any_value(mx) AS mx,
           unnest(duck_blocks_sections_structs(list(struct_pack(kind := kind, element_type := element_type,
               content := content, level := level, encoding := encoding, attributes := attributes,
               element_order := element_order) ORDER BY element_order))) AS s
    FROM b WHERE in_hd GROUP BY filename
),
h AS (
    SELECT filename, mx, s.section_id AS section_id, s.section_path AS section_path, s.parent_id AS parent_id,
           s.level::INTEGER AS level, s.title AS title, s.start_order::INTEGER AS start_order
    FROM st
),
n AS (
    SELECT *,
           min(CASE WHEN level <= 1 THEN start_order END) OVER f AS n1,
           min(CASE WHEN level <= 2 THEN start_order END) OVER f AS n2,
           min(CASE WHEN level <= 3 THEN start_order END) OVER f AS n3,
           min(CASE WHEN level <= 4 THEN start_order END) OVER f AS n4,
           min(CASE WHEN level <= 5 THEN start_order END) OVER f AS n5,
           min(CASE WHEN level <= 6 THEN start_order END) OVER f AS n6,
           min(CASE WHEN level <= 7 THEN start_order END) OVER f AS n7,
           min(CASE WHEN level <= 8 THEN start_order END) OVER f AS n8,
           min(CASE WHEN level <= 9 THEN start_order END) OVER f AS n9,
           min(start_order) OVER f AS nx
    FROM h
    WINDOW f AS (PARTITION BY filename ORDER BY start_order DESC ROWS BETWEEN UNBOUNDED PRECEDING AND 1 PRECEDING)
),
e AS (
    SELECT filename, section_id, section_path, parent_id, level, title, start_order,
           coalesce(CASE level WHEN 1 THEN n1 WHEN 2 THEN n2 WHEN 3 THEN n3 WHEN 4 THEN n4 WHEN 5 THEN n5
                               WHEN 6 THEN n6 WHEN 7 THEN n7 WHEN 8 THEN n8 WHEN 9 THEN n9 ELSE nx END - 1,
                    mx)::INTEGER AS end_order
    FROM n
)
)SQL";
static const std::string DOC_SECTIONS_ROWS_SQL = "WITH b AS (" + DOC_SECTIONS_B_HEAD + DOC_SECTIONS_B_TAIL + ")," +
                                                 DOC_SECTIONS_MID + "SELECT * FROM e ORDER BY filename, start_order";
static const std::string DOC_SECTIONS_TEXT_SQL = "WITH b AS MATERIALIZED (" + DOC_SECTIONS_B_HEAD + DOC_SECTIONS_B_HD +
                                                 DOC_SECTIONS_B_TAIL + ")," + DOC_SECTIONS_MID + R"SQL(,
tx AS (
    SELECT filename, hd,
           duck_blocks_to_text(list(struct_pack(kind := kind, element_type := element_type, content := content,
               level := level, encoding := encoding, attributes := attributes, element_order := element_order)
               ORDER BY element_order)) AS content
    FROM b WHERE hd IS NOT NULL AND NOT in_hd GROUP BY filename, hd
)
SELECT e.*, coalesce(tx.content, '') AS content
FROM e LEFT JOIN tx ON tx.filename = e.filename AND tx.hd = e.start_order
ORDER BY e.filename, e.start_order
)SQL";

const DefaultTableMacro DOC_SECTIONS_ROWS_MACRO = {DEFAULT_SCHEMA,
                                                   "panduck_doc_sections_rows",
                                                   {"srcs", "format", "expand_embedded", nullptr},
                                                   {{nullptr, nullptr}},
                                                   DOC_SECTIONS_ROWS_SQL.c_str()};
const DefaultTableMacro DOC_SECTIONS_TEXT_MACRO = {DEFAULT_SCHEMA,
                                                   "panduck_doc_sections_text",
                                                   {"srcs", "format", "expand_embedded", nullptr},
                                                   {{nullptr, nullptr}},
                                                   DOC_SECTIONS_TEXT_SQL.c_str()};

//! The guards are doc_toc's: a NULL option is refused by name, and the installed duck_block_utils
//! must have the functions the query names (asked of the catalog, not of a version function).
const DefaultTableMacro DOC_SECTIONS_MACRO = {
    DEFAULT_SCHEMA,
    "doc_sections",
    {"src", nullptr},
    {{"format", "'auto'"}, {"expand_embedded", "false"}, {"content", "false"}, {nullptr, nullptr}},
    R"SQL(
SELECT * FROM query(
    CASE WHEN format IS NULL
    THEN error('panduck: cannot use NULL as argument for "format"')
    WHEN content IS NULL
    THEN error('panduck: cannot use NULL as argument for "content"')
    -- A NULL element is named as one, as in read_panduck_doc. Quoted below it would be '' and the
    -- read would name an empty path.
    WHEN list_bool_or(list_transform(panduck_source_list(src), lambda p: p IS NULL))
    THEN error('panduck: a multi-document source contains a NULL path')
    WHEN NOT panduck_ensure_extension('duck_block_utils')
    THEN error('panduck: doc_sections needs the duck_block_utils extension (INSTALL duck_block_utils FROM community)')
    WHEN NOT panduck_function_exists('duck_blocks_sections_structs')
         OR (content AND NOT panduck_function_exists('duck_blocks_to_text'))
    THEN error('panduck: doc_sections needs duck_block_utils >= 3.0.0; the installed build lacks '
               'duck_blocks_sections_structs or duck_blocks_to_text. Run UPDATE EXTENSIONS, or see '
               'panduck_dependencies()')
    ELSE 'SELECT * FROM panduck_doc_sections_' || CASE WHEN content THEN 'text' ELSE 'rows' END || '([' ||
         array_to_string(list_transform(panduck_source_list(src), lambda p: panduck_quote(p)), ', ') || '], ' ||
         panduck_quote(format) || ', ' || coalesce(expand_embedded::BOOLEAN, false)::VARCHAR || ')'
    END
)
)SQL"};

//! doc_reader -- READING MODE: the page without its named chrome (duckeye ask 5).
//!
//! Taken from duckeye's duckeye_reader (feat/reader-mode d959ad3), so that duckeye, its
//! Android app and panduck run one copy. THE RULE IS CORDEXA'S: remove named structure
//! only, never content judged to be junk. webbed gives <header>, <nav>, <main>,
//! <article>, <aside> and <footer> as `section` blocks with attributes['role'].
//!   - Kept: the <main>, else every <article>, else the whole document.
//!   - Dropped from what is kept: nav and aside, and a header or footer unless it sits
//!     inside an article (the article's own title block or byline).
//!   - Metadata (kind='value') keeps title, author and description; the rest of <meta>
//!     is presentation (viewport, twitter:*, react-*).
//! A section's subtree is the blocks after it, up to the next block at its level or
//! above. The rule text below is duckeye's, unchanged: duckeye's output must stay
//! byte-identical when it switches.
//!
//! THE SHAPE IS THE PERFORMANCE. duckeye measured four shapes of this same logic on a
//! 7,335-block Wikipedia page, DuckDB 2.0: an EXISTS or self-join over the unnested
//! blocks, 43 s; blocks[i] inside a per-block lambda, 23 s (the captured list is copied
//! per call); spans passed to the lambda as macro arguments, 34 s (expansion inlines
//! them per block); spans computed ONCE and passed as values, 0.3 s. So `spans`, `keep`
//! and `chrome` are columns of MATERIALIZED CTEs, and the per-block lambda indexes with
//! `lambda b, i` and mentions nothing but values.
//!
//! A TABLE MACRO, for the same reason as doc_section_blocks: a scalar macro over a
//! 72,000-block list ran out of memory. Each head defines `lst`, one row holding the
//! list `bl`; DOC_READER_BODY does the rest. Rows come back in list order, with each
//! block's own element_order.
static const std::string DOC_READER_PATH_HEAD = R"SQL(
WITH lst AS MATERIALIZED (SELECT list(d ORDER BY d.element_order) AS bl FROM read_panduck_doc(
    -- One document, refused by name otherwise: see DOC_SECTION_PATH_HEAD.
    CASE WHEN len(panduck_source_list(src)) > 1
         THEN error('panduck: doc_reader takes a single document; element_order restarts '
                    'per document, so a glob or list interleaves them. Use '
                    'doc_reader_blocks on one document''s list')
         ELSE panduck_source_list(src)[1] END, format := format,
    expand_embedded := expand_embedded) d),)SQL";

static const std::string DOC_READER_BLOCKS_HEAD = R"SQL(
WITH lst AS MATERIALIZED (SELECT blocks AS bl),)SQL";

static const std::string DOC_READER_BODY = R"SQL(
-- The named sections, as values: list position, level and role.
named AS MATERIALIZED (SELECT bl, list_transform(bl, lambda b: b.level) AS levels,
    list_filter(list_transform(bl, lambda b, i: {'i': i, 'lv': b.level, 'role': b.attributes['role'],
                                                  'section': b.kind = 'block' AND b.element_type = 'section'}),
                lambda s: s.section AND s.role IN ('main', 'article', 'header', 'nav', 'aside', 'footer')) AS named
    FROM lst),
-- Each section's span [i, stop): up to the next block at its level or above.
spans AS MATERIALIZED (SELECT bl, list_transform(named, lambda s: {'i': s.i, 'role': s.role,
    'stop': coalesce(s.i + list_position(list_transform(levels[s.i + 1:], lambda l: l <= s.lv), true),
                     len(levels) + 1)}) AS spans
    FROM named),
cut AS MATERIALIZED (SELECT bl,
    CASE WHEN len(list_filter(spans, lambda s: s.role = 'main')) > 0
         THEN list_filter(spans, lambda s: s.role = 'main')
         ELSE list_filter(spans, lambda s: s.role = 'article') END AS keep,
    list_filter(spans, lambda c: c.role IN ('nav', 'aside')
      OR (c.role IN ('header', 'footer')
          AND len(list_filter(spans, lambda a: a.role = 'article' AND c.i > a.i AND c.i < a.stop)) = 0)) AS chrome
    FROM spans),
kept AS (SELECT list_filter(bl, lambda b, i:
      CASE WHEN b.kind = 'value' THEN b.attributes['key'] IN ('title', 'author', 'description')
           ELSE (len(keep) = 0 OR len(list_filter(keep, lambda k: i >= k.i AND i < k.stop)) > 0)
                AND len(list_filter(chrome, lambda c: i >= c.i AND i < c.stop)) = 0 END) AS r
    FROM cut)
SELECT x.kind, x.element_type, x.content, x.level, x.encoding, x.attributes, x.element_order
FROM (SELECT unnest(r) AS x, generate_subscripts(r, 1) AS pos FROM kept)
ORDER BY pos
)SQL";

static const std::string DOC_READER_SQL = DOC_READER_PATH_HEAD + DOC_READER_BODY;
static const std::string DOC_READER_BLOCKS_SQL = DOC_READER_BLOCKS_HEAD + DOC_READER_BODY;

const DefaultTableMacro DOC_READER_MACRO = {DEFAULT_SCHEMA,
                                            "doc_reader",
                                            {"src", nullptr},
                                            {{"format", "'auto'"}, {"expand_embedded", "false"}, {nullptr, nullptr}},
                                            DOC_READER_SQL.c_str()};

const DefaultTableMacro DOC_READER_BLOCKS_MACRO = {
    DEFAULT_SCHEMA, "doc_reader_blocks", {"blocks", nullptr}, {{nullptr, nullptr}}, DOC_READER_BLOCKS_SQL.c_str()};

//! THE IMPLEMENTATION. read_pdf_blocks below is a thin gate in front of it.
//!
//! SPLIT BECAUSE A MACRO BODY IS BOUND LAZILY, ON INVOCATION. This body names
//! read_pdf_elements, which the `pdf` COMMUNITY EXTENSION provides -- not
//! panduck. Without that extension the binder fails before any guard inside the
//! body could run, and an external user (#25) following the README got
//!
//!     Catalog Error: Table Function with name read_pdf_elements does not
//!     exist! Did you mean "read_pdf_blocks"?
//!
//! an error naming a function they never typed, suggesting the one they did. No
//! CASE inside this body can prevent that: binding precedes evaluation.
//!
//! Because a macro is bound only when CALLED, a wrapper that decides NOT to
//! call this one never binds it -- so the gate lives one level up, and this
//! body is reached only once the extension is known to be present. That also
//! keeps the pages regexes and the heading dense_rank exactly as they were
//! rather than re-escaped into a query() string, which is the fragile way to
//! have done this.
const DefaultTableMacro READ_PDF_BLOCKS_IMPL_MACRO = {DEFAULT_SCHEMA,
                                                      "panduck_pdf_blocks_impl",
                                                      {"src", nullptr},
                                                      {{"pages", "''"}, {nullptr, nullptr}},
                                                      R"SQL(
WITH lvl AS (
    SELECT font_size, dense_rank() OVER (ORDER BY font_size DESC) AS hl
    -- GATED HERE TOO. read_pdf_blocks is a PUBLIC entry point, not only a dispatch
    -- target, so read_panduck_doc's gate does not cover it: with pdf disabled,
    -- read_panduck_doc('x.pdf') refused while read_pdf_blocks('x.pdf') went straight
    -- through -- a second door onto the same content.
    FROM (SELECT DISTINCT font_size FROM query(concat(
              CASE WHEN panduck_function_exists('pdf_text') THEN 'SELECT * FROM read_pdf(' ELSE 'SELECT * FROM read_pdf_elements(' END,
              panduck_quote(CASE WHEN NOT panduck_reader_enabled('pdf') THEN error('panduck: reader for format ''pdf'' is disabled (see panduck_enabled_readers and panduck_disabled_readers)') ELSE src END),
              CASE WHEN panduck_function_exists('pdf_text') THEN ', grain := ''element''' ELSE '' END, ')')) WHERE element_type = 'heading')
), raw AS (
    SELECT page_number, element_idx, element_type, text, font_size
    FROM query(concat(
        CASE WHEN panduck_function_exists('pdf_text') THEN 'SELECT * FROM read_pdf(' ELSE 'SELECT * FROM read_pdf_elements(' END,
        panduck_quote(CASE WHEN NOT panduck_reader_enabled('pdf') THEN error('panduck: reader for format ''pdf'' is disabled (see panduck_enabled_readers and panduck_disabled_readers)') ELSE src END),
        CASE WHEN panduck_function_exists('pdf_text') THEN ', grain := ''element''' ELSE '' END,
        -- Preserve NULL-page errors before rendering numeric arguments.
        ', first_page := ', (CASE WHEN pages = '' THEN 1
                           WHEN regexp_matches(pages, '^[0-9]+(-[0-9]+)?$')
                               THEN split_part(pages, '-', 1)::INTEGER
                           ELSE error('panduck: pages must be N or N-M, got ' || coalesce(pages, '<NULL>')) END)::VARCHAR,
        ', last_page := ', (CASE WHEN pages = '' THEN 2147483647
                          WHEN regexp_matches(pages, '^[0-9]+$') THEN pages::INTEGER
                          WHEN regexp_matches(pages, '^[0-9]+-[0-9]+$')
                              THEN split_part(pages, '-', 2)::INTEGER
                          ELSE error('panduck: pages must be N or N-M, got ' || coalesce(pages, '<NULL>')) END)::VARCHAR,
        ')'))
), e AS (
    -- A page_break BLOCK opens each page, which is how duck_block_utils models pagination:
    -- duck_blocks_get_pages and duck_blocks_page_rows scan for element_type='page_break'
    -- and read page_number OFF THE BREAK (doc_macros.cpp:201, :324), treating everything
    -- between breaks as that page's content. Blocks do not carry their own page there.
    --
    -- This shipped without breaks first, and duck_blocks_page_rows returned 0 rows for a
    -- two-page PDF -- the pagination function could not see the pagination. Renaming the
    -- per-block key from 'page' to 'page_number' did not fix it either, because the
    -- mismatch was never the key: it was two different MODELS of the same concept.
    -- TYPE_PAGE = "page_break" is canonical vocabulary and panduck's own EPUB reader
    -- already emits it (epub_reader.cpp:629), so this reader was the outlier.
    --
    -- THE MARKER IS THE ONLY CARRIER OF page_number. It was once stamped on every block too,
    -- as a panduck convention, so that a caller could filter rows by page without a join.
    -- duck_block_utils ruled that excessive (the marker is what their page machinery reads;
    -- the per-block copy is redundant emission), Teague confirmed it, and duckeye -- the
    -- consumer whose page-level retrieval was the reason to hesitate -- confirmed by grep
    -- that it reads the attribute NOWHERE: its only occurrence is duckeye WRITING markers of
    -- its own, which this reader now makes unnecessary. Selecting pages happens at the
    -- reader via first_page/last_page, so filtering blocks by page would already mean
    -- parsing the whole document to discard most of it.
    SELECT page_number, element_idx, element_type, text, font_size,
           row_number() OVER (ORDER BY page_number, element_idx) - 1 AS ord
    FROM (SELECT page_number, -1 AS element_idx, 'page_break' AS element_type,
                 NULL AS text, NULL::DOUBLE AS font_size
          FROM (SELECT DISTINCT page_number FROM raw)
          UNION ALL SELECT page_number, element_idx, element_type, text, font_size FROM raw)
)
SELECT 'block' AS kind,
       CASE e.element_type WHEN 'heading' THEN 'heading'
                           WHEN 'list_item' THEN 'list_item'
                           WHEN 'page_break' THEN 'page_break'
                           ELSE 'paragraph' END AS element_type,
       regexp_replace(e.text, '^\s*(•|\d+\.)\s+', '') AS content,
       1 AS level,
       'text' AS encoding,
       -- 'page_number', NOT 'page'. duck_block_utils' duck_blocks_get_pages and
       -- duck_blocks_page_rows both read attributes['page_number'] (doc_macros.cpp:201,
       -- :324). This shipped as 'page' first and duck_blocks_page_rows returned 0 rows for
       -- a two-page PDF -- the pagination function could not see the pagination. Nothing
       -- caught it: the vocabulary publishes no ATTR_ constant for this, so check-vocabulary
       -- has nothing to compare against, and every arm of that check is about constants that
       -- ARE published rather than keys a producer invented.
       map_from_entries(list_filter([
           {k: 'page_number', v: CASE WHEN e.element_type = 'page_break'
                                      THEN e.page_number::VARCHAR END},
           {k: 'heading_level', v: CASE WHEN e.element_type = 'heading' THEN lvl.hl::VARCHAR END},
           {k: 'list_type', v: CASE WHEN e.element_type = 'list_item'
                                    THEN CASE WHEN regexp_matches(e.text, '^\s*\d+\.')
                                              THEN 'ordered' ELSE 'bullet' END END}
       ], lambda x: x.v IS NOT NULL)) AS attributes,
       e.ord::INTEGER AS element_order
FROM e LEFT JOIN lvl ON e.font_size = lvl.font_size
ORDER BY e.ord
)SQL"};

const DefaultTableMacro READ_DOC_MACRO = {DEFAULT_SCHEMA,
                                          "read_panduck_doc",
                                          {"src", nullptr},
                                          // `attributes` IS THE FIRST OPTION INTENT to reach dispatch, and it exists
                                          // here rather than only in panduck_read_arms_opt's own test for a reason:
                                          // an option the dispatcher cannot be asked for is a feature that exists
                                          // solely inside its own assertion. Its default is the 'default' sentinel,
                                          // which renders to nothing -- so an unchanged call generates byte-identical
                                          // SQL to what it generated before options existed, which is the property
                                          // the plural and single-path string assertions pin.
                                          {{"format", "'auto'"},
                                           {"pages", "''"},
                                           {"filename", "false"},
                                           {"attributes", "'default'"},
                                           // The escape hatch (Task 7): a caller who already knows a sibling reader's
                                           // exact parameter name says so directly, rather than panduck growing a
                                           // vocabulary entry -- and a registry row -- per sibling option. `MAP {}`
                                           // is empty by construction, which is what keeps an unchanged call
                                           // byte-identical: panduck_render_params(MAP {}) renders '' without
                                           // consulting anything.
                                           {"reader_params", "MAP {}"},
                                           // EXPANDING EMBEDDED FRAGMENTS IS OPT-IN, and the default is what keeps
                                           // the reader's isolation intact. ipynb_reader.cpp holds a markdown cell
                                           // raw on the argument that "one consistent behaviour beats two that vary
                                           // by environment" -- a reader whose output depends on which extensions
                                           // happen to be installed is worse than one that consistently defers. A
                                           // parameter defaulting to false preserves exactly that: an unchanged call
                                           // reads identically with or without the markdown extension present. Asking
                                           // for expansion is asking for the dependency, knowingly.
                                           {"expand_embedded", "false"},
                                           {nullptr, nullptr}},
                                          R"SQL(
SELECT * FROM query(panduck_wrap_expand(
    CASE
        -- NULL IS NOT A VALUE FOR A NAMED PARAMETER, and DuckDB CORE is the standard this
        -- family was aligned to: read_csv('a.csv', filename := NULL) and read_json(...) both
        -- raise `Cannot use NULL as argument for "filename"`. panduck silently defaulting
        -- was therefore two defects at once -- accept-and-ignore, and a divergence from core
        -- on the very parameter whose name, column and deliberate refusal of the
        -- string-rename form were all settled by "same as core". MEASURED before this fix:
        -- filename := NULL returned SEVEN columns from a single path, a glob and a pdf alike,
        -- with provenance silently off; format := NULL read the document by auto-detection.
        --
        -- THIS IS THE SAME DEFECT IN ITS FOURTH COSTUME. It has now appeared as a `<>`
        -- comparison (NULL falsifies the condition), as a renderer sentinel (NULL read as
        -- 'default'), as this `CASE WHEN filename` (NULL is not TRUE, so provenance is
        -- quietly off), and as `coalesce` inside panduck_resolved_format (NULL reads as
        -- 'auto'). The shape is always the same: a NULL takes the same path the DEFAULT
        -- takes, so the caller cannot tell that what they asked for did not happen. Checked
        -- deliberately across every named parameter this macro family accepts rather than
        -- only the ones already reported.
        --
        -- `pages` IS REFUSED FURTHER DOWN AND IN DIFFERENT WORDS, deliberately. `filename`
        -- and `format` are panduck's own parameters and answer to core; `pages` is parsed by
        -- read_pdf_blocks, so dispatch matches THAT function's refusal verbatim so the two
        -- paths cannot disagree about the same argument. Each matches its own authority,
        -- which is one rule, not two.
        WHEN filename IS NULL
            THEN error('panduck: cannot use NULL as argument for "filename"')

        WHEN format IS NULL
            THEN error('panduck: cannot use NULL as argument for "format"')

        -- SAME RULING FOR `reader_params`, the escape hatch this task adds: a caller
        -- writing reader_params := NULL is not the same caller as one who wrote nothing,
        -- and DuckDB core agrees -- read_csv('a.csv', filename := NULL) raises rather than
        -- falling back to a default. Without this guard, panduck_render_params's own
        -- default null-propagation would turn a NULL argument into a NULL rendering, which
        -- concatenates through the whole reader call and produces NULL SQL text for
        -- query() -- the same "accepted, then destroyed before dispatch could see it"
        -- shape `attributes` and `filename` were already found in.
        WHEN reader_params IS NULL
            THEN error('panduck: cannot use NULL as argument for "reader_params"')

        -- `pages` ON A PLURAL SOURCE IS REFUSED OUTRIGHT, deliberately BEFORE the
        -- single-format `pages` guard below and BEFORE the format is ever resolved.
        -- Review round 2: the existing guard below only rejects `pages` when the
        -- resolved format is not 'pdf' -- which means read_panduck_doc('*.pdf',
        -- pages := '2') currently PASSES it, because the format resolves to 'pdf' even
        -- though the source is a glob. That is forward-safety, not redundancy: the
        -- moment PDF (or any format) gains a plural arm, that combination would start
        -- silently dropping `pages` again, the identical defect class. Subsuming the
        -- glob case here, ahead of any format resolution, closes that off pre-emptively
        -- rather than waiting for it to be found the same way Finding 3 was.
        --
        -- `IS DISTINCT FROM`, NOT `<>`, AND THAT IS THE WHOLE GUARD. `NULL <> ''` is NULL,
        -- not TRUE, so a caller writing pages := NULL skipped both of these guards entirely
        -- and got the parameter accepted and silently ignored -- measured:
        -- read_panduck_doc('constructs.odt', pages := NULL) returned all 54 rows, and
        -- read_panduck_doc('*.odt', pages := NULL) returned all 180. That is the exact
        -- defect these guards exist to close, reachable by passing NULL instead of a value,
        -- which is how the class survives a fix that only looks at non-NULL arguments. The
        -- round-2 error() audit found error(NULL) silently returning NULL; this is its
        -- twin one level up, in the CONDITION rather than the message.
        WHEN pages IS DISTINCT FROM '' AND (typeof(src) LIKE '%[]' OR panduck_is_glob(src::VARCHAR))
            THEN error('panduck: pages applies to a single document; ' ||
                       coalesce(src::VARCHAR, '<NULL>') || ' names more than one')

        -- `pages` WAS ACCEPTED AND IGNORED BY EVERY FORMAT. It has been declared here
        -- since this macro was written and was never referenced in the body, so
        -- pages := '2' and pages := 'utter nonsense' both returned the whole document.
        -- PDF now honours it; nothing else has pages to honour, and saying so is the
        -- point -- silently ignoring a parameter is how it came to read as a feature.
        --
        -- RUNS BEFORE THE PLURAL BRANCH, deliberately, so a glob inherits the same
        -- refusal a plain path gets: read_panduck_doc('*.odt', pages := 'nonsense') must
        -- raise rather than silently ignore pages, which is exactly the defect this guard
        -- exists to name. panduck_resolved_format(src::VARCHAR, format) still resolves
        -- correctly for a bare glob STRING here -- '*.odt' ends in '.odt' same as
        -- 'x.odt' does -- because this guard runs before src is expanded into a list.
        --
        -- panduck_resolved_format(...) is PROVABLY NON-NULL whenever this WHEN selects:
        -- the condition itself requires it to literally not equal 'pdf', which cannot be
        -- true for a NULL value (NULL <> 'pdf' is NULL, not TRUE) -- so no coalesce is
        -- needed on the interpolation below. Verified in the round-2 error() audit.
        --
        -- `IS DISTINCT FROM` for the same reason as the guard above; see its comment.
        WHEN pages IS DISTINCT FROM '' AND panduck_resolved_format(src::VARCHAR, format) <> 'pdf'
            THEN error('panduck: pages applies only to paginated formats (pdf); ' ||
                       panduck_resolved_format(src::VARCHAR, format) || ' has no pages')

        -- THE ONE HOLE THE TWO GUARDS ABOVE CANNOT REACH: a single PDF with pages := NULL.
        -- Both guards now fire for a NULL, but neither SELECTS here -- the first needs a
        -- plural source and the second needs a non-pdf format -- so a NULL fell through to
        -- the pdf branch below, where panduck_quote coalesces NULL to '' and the read
        -- quietly returned every page. Dispatch and the function it delegates to disagreed
        -- about the same argument: read_pdf_blocks(src, pages := NULL) raises this exact
        -- message on its own (see its first_page/last_page CASE). Fixing the guards and
        -- leaving this would have meant closing the hole for every format EXCEPT the one
        -- where `pages` actually means something. The wording is read_pdf_blocks' verbatim,
        -- so the two paths now refuse identically as well as both refusing.
        WHEN pages IS NULL
            THEN error('panduck: pages must be N or N-M, got <NULL>')

        -- src::VARCHAR IS COALESCED HERE (round-2 error() audit) because this branch is
        -- reachable with a NULL src: a caller forcing format := 'data' explicitly makes
        -- panduck_resolved_format resolve to 'data' regardless of src, e.g.
        -- read_panduck_doc(NULL, format := 'data'). Without the coalesce, the
        -- concatenation is NULL, error(NULL) returns NULL instead of raising (DuckDB
        -- behaviour: error(NULL) IS NULL is true), and the CASE silently produces NULL
        -- SQL text instead of the named refusal.
        WHEN panduck_resolved_format(src::VARCHAR, format) = 'data'
            THEN error('panduck: ' || coalesce(src::VARCHAR, '<NULL>') ||
                       ' is a data format, not a document. Use read_panduck_table instead.')

        -- PLURAL SOURCES. Resolved to a path list, then one arm per path. This branch runs
        -- only when the source is not a single plain path, so a caller naming one file
        -- generates exactly the SQL it generates today -- byte-identical, asserted.
        --
        -- Runs AFTER the pages and data-format guards above (moved here in review), so a
        -- glob string is checked by them exactly like a plain path is before ever being
        -- expanded into a list. Placed BEFORE the generic branch below, which requires a
        -- resolvable single format and would misfire on a list or a glob string.
        --
        -- CORRECTED IN ROUND 2: this comment previously claimed the bare-glob empty-match
        -- raise below was "what catches a bare glob matching nothing". That is no longer
        -- true and saying so was left standing as a stale claim. panduck_source_list now
        -- raises per element BEFORE returning (see that macro's comment), including for a
        -- bare unmatched glob -- so the error() below is *dead* for that case: the
        -- exception fires inside panduck_source_list, before len(...) is ever evaluated
        -- out here. The one case this dispatch-level check still catches on its own is a
        -- literal empty-list ARGUMENT, e.g. read_panduck_doc([]) -- flatten() over zero
        -- elements raises nothing per-element (there is nothing to iterate), so len(...) =
        -- 0 genuinely reaches here. src::VARCHAR is non-NULL whenever this fires: the only
        -- way in is a real (non-NULL) empty list, whose ::VARCHAR cast is the string '[]'.
        WHEN typeof(src) LIKE '%[]' OR panduck_is_glob(src::VARCHAR)
            THEN CASE WHEN len(panduck_source_list(src)) = 0
                 THEN error('panduck: no files matched ' || src::VARCHAR)
                 ELSE panduck_read_arms_opt(panduck_source_list(src), filename, 'attributes', attributes, reader_params := reader_params) END

        -- POLICY: A DISABLED READER RAISES, AND IT RAISES HERE -- above every format branch
        -- and above the code fallback, which is the whole point. The fallback answers any
        -- source nothing else claimed, so a reader that was merely "skipped" when disabled
        -- would come back as a syntax-highlighted parse tree of the document's own text,
        -- with no error. A security control that produces silently wrong output is worse
        -- than no control.
        --
        -- Placed AFTER the plural branch so src is known scalar here; the plural path is
        -- gated inside panduck_read_arms_opt, which both branches funnel through.
        -- coalesce(..., 'code') so the fallback is itself a nameable format: turning off
        -- 'code' is the difference between "read documents, or say you cannot" and "read
        -- documents, or hand back a parse tree".
        WHEN NOT panduck_reader_enabled(panduck_policy_format(src::VARCHAR, format))
            THEN error('panduck: reader for format ''' ||
                       panduck_policy_format(src::VARCHAR, format) ||
                       ''' is disabled (see panduck_enabled_readers and panduck_disabled_readers)')

        -- GENERIC: the registry names a table function that emits duck_blocks, so call
        -- it. One path for builtin flat readers (rtf, markdown) and for anything a user
        -- registered with panduck_register_doc_reader. panduck_read_arms with a
        -- single-element list generates exactly the same SQL the hand-built string used
        -- to, because with_filename := false is a no-op projection -- byte-identical,
        -- asserted by doc_namespace.test, reader_registry.test and html_reader.test.
        --
        -- THE EXTENSION-NULL CHECK IS HOISTED (round-2 error() audit), mirroring the
        -- identical fix in panduck_read_arms: a user can register a doc reader with
        -- panduck_register_doc_reader('', function, extensions) -- an empty reader_ext,
        -- meaning "no companion extension needed". panduck_reader_extension_for then
        -- answers NULL, panduck_ensure_extension(NULL) answers NULL (not TRUE), and the
        -- old ELSE concatenated that NULL into the message, so error(NULL) silently
        -- returned NULL instead of raising. Hoisting the IS NULL check into the WHEN means
        -- a NULL reader_ext takes the SAME path a real extension that loaded fine would,
        -- which is correct: no companion extension means nothing to ensure. Once past this
        -- hoist, reader_extension_for(src::VARCHAR) is guaranteed NON-NULL in the ELSE
        -- below (the OR would otherwise have already selected the THEN), so no coalesce is
        -- needed there.
        --
        -- AND THE HOIST ABOVE WAS ONLY HALF OF IT -- it fixed the message, not the routing.
        -- An empty reader_ext also makes the FORMAT empty, and RegistryFieldFun maps empty
        -- to NULL, so panduck_format_for answers NULL for such an entry. With `=`, the
        -- comparison below was NULL = NULL -> NULL -> never TRUE, and the whole branch was
        -- skipped: the read fell through to the CODE fallback and handed back a
        -- syntax-highlighted parse tree instead of the reader the caller registered, with
        -- no error to say so. `IS NOT DISTINCT FROM` is why.
        --
        -- IT CANNOT OVER-FIRE, and the reason is the conjunct above rather than this one.
        -- `IS NOT DISTINCT FROM` differs from `=` only when both sides are NULL, i.e. only
        -- when panduck_format_for(src) IS NULL and format is 'auto'. Reaching here at all
        -- already requires a registry entry naming a function, and no builtin entry has a
        -- function with an empty format -- the fourteen rows with a NULL function are the
        -- fourteen with no function at all, and the first conjunct excludes every one. An
        -- explicit `format :=` makes panduck_resolved_format non-NULL against a NULL
        -- panduck_format_for, which is FALSE under both spellings. Measured, not reasoned:
        -- register_reader.test asserts the routing and the full suite asserts the rest.
        WHEN panduck_reader_function_for(src::VARCHAR) IS NOT NULL
             AND panduck_resolved_format(src::VARCHAR, format) IS NOT DISTINCT FROM panduck_format_for(src::VARCHAR)
            THEN CASE WHEN panduck_reader_extension_for(src::VARCHAR) IS NULL
                      OR panduck_ensure_extension(panduck_reader_extension_for(src::VARCHAR))
                 THEN panduck_read_arms_opt([src::VARCHAR], filename, 'attributes', attributes, reader_params := reader_params)
                 ELSE error('panduck: ' || src::VARCHAR || ' needs the ' ||
                            panduck_reader_extension_for(src::VARCHAR) || ' extension') END

        -- EVERY BRANCH BELOW THIS LINE IS SPECIAL-CASED AND CANNOT CARRY AN OPTION: pdf,
        -- zim, toml/yaml, the text fallbacks and the code fallback all build their own SQL
        -- rather than going through panduck_read_arms_opt, so `attributes` would be
        -- ACCEPTED AND SILENTLY IGNORED there -- the exact shape `pages` had for the whole
        -- life of this macro, which is how it came to read as a working feature. Refusing
        -- by name costs one branch and closes the class off for every intent added later.
        -- Placed AFTER the generic branch, so a source that CAN honour the option still
        -- does; reached only when nothing above claimed the source.
        --
        -- `IS DISTINCT FROM`, NOT `<>`: `NULL <> 'default'` is NULL, not TRUE, so
        -- read_panduck_doc('two_pages.pdf', attributes := NULL) skipped this guard and
        -- returned all 45 rows -- the parameter accepted and ignored, reached by passing
        -- NULL instead of a value. Measured, and identical in shape to the `pages` guards
        -- above, which inherited it. One pattern, fixed in one place at a time.
        WHEN attributes IS DISTINCT FROM 'default'
            THEN error('panduck: attributes is not supported for ' ||
                       coalesce(panduck_resolved_format(src::VARCHAR, format), 'this source'))

        -- `reader_params` GETS THE SAME REFUSAL, for the same reason: pdf, zim, toml/yaml
        -- and the text and code fallbacks below build their own SQL directly rather than
        -- through panduck_read_arms_opt, so a reader_params entry would otherwise be
        -- ACCEPTED AND SILENTLY IGNORED on exactly the branches that cannot thread it --
        -- the `pages` shape again, closed off here before any caller can find it the same
        -- way `pages` was found: by trusting that a named parameter which is accepted does
        -- something.
        --
        -- `IS DISTINCT FROM`, NOT `<>`, because panduck_resolved_format is NULL for the code
        -- fallback (no registry format and format := 'auto') -- precisely the one branch
        -- with no name of its own, and precisely where `NULL <> MAP {}` (itself NULL, not
        -- TRUE) would have skipped this guard and let the defect survive where nothing else
        -- covers it.
        WHEN reader_params IS DISTINCT FROM MAP {}
            THEN error('panduck: reader_params is not supported for ' ||
                       coalesce(panduck_resolved_format(src::VARCHAR, format), 'this source'))

        -- `filename` HAS NO REFUSAL: every single-file branch below projects the column, as the
        -- generic branch does, so `filename := true` on one file returns the eighth column,
        -- last, whatever reads it. A refusal stood here for the branches that could not
        -- project it, and it broke the ATTACH views, which read with filename := true and
        -- a FORMAT (ATTACH 'page' (TYPE panduck, FORMAT 'html')). The branches that build
        -- their own SQL add `, <src> AS filename` the way the pdf, toml and yaml ones do.

        -- PANDOC'S OWN AST, reached by format := 'pandoc' and never by extension. The
        -- generic branch above derives its reader from the file's SUFFIX, and this format
        -- deliberately claims none -- so it needs a branch of its own or it is
        -- unreachable through dispatch entirely.
        WHEN panduck_resolved_format(src::VARCHAR, format) = 'pandoc'
            THEN 'SELECT *' ||
                 CASE WHEN filename THEN ', ' || panduck_quote(src::VARCHAR) || ' AS filename' ELSE '' END ||
                 ' FROM read_pandoc_blocks(' || panduck_quote(src::VARCHAR) || ')'

        -- LIST-producing branches: these unpack BY NAME.
        -- PDF delegates to read_pdf_blocks, which is where `pages` actually means
        -- something. This gate stays for dispatch's own message; read_pdf_blocks ALSO
        -- carries one now (#25), which this comment used to say was impossible -- see the
        -- correction on READ_PDF_BLOCKS_IMPL_MACRO. Both gates are load-bearing: this one
        -- names the source path, that one answers a direct call.
        --
        -- filename is projected here too, the same way the generic branch does it --
        -- otherwise read_panduck_doc('report.pdf', filename := true) would accept the
        -- parameter and silently ignore it, which is the exact defect `pages` had before
        -- this plan, on a single row-count instead of a whole page.
        WHEN panduck_resolved_format(src::VARCHAR, format) = 'pdf'
            THEN CASE WHEN panduck_ensure_extension('pdf')
                 THEN 'SELECT *' ||
                      CASE WHEN filename THEN ', ' || panduck_quote(src::VARCHAR) || ' AS filename' ELSE '' END ||
                      ' FROM read_pdf_blocks(' || panduck_quote(src::VARCHAR) ||
                      ', pages := ' || panduck_quote(pages) || ')'
                 -- SAME GUIDANCE AS THE read_pdf_blocks GATE BELOW, because this is the
                 -- path panduck's own docs RECOMMEND. Issue #25's reply told the reporter
                 -- that read_panduck_doc "routes through panduck's own dispatch and says so
                 -- in panduck's words" -- and this arm then said less than the direct call
                 -- did, naming the missing extension but not how to get it. The better
                 -- message belongs on the better-advertised path.
                 ELSE error('panduck: pdf needs the pdf extension '
                            '(INSTALL pdf FROM community; LOAD pdf)') END

        -- A config tree is entirely document metadata, so it becomes ONE metadata block.
        --
        -- This carried a deferral -- "when kind='value' lands this should become value
        -- elements, MetaMap is the shape a nested key-value tree wants" -- and the deferral
        -- was OVERTAKEN rather than met. kind='value' did land, and the answer went the
        -- other way: the ruling is that panduck keeps the blob verbatim and does not parse
        -- it at all, so there is no tree to shape. Removed rather than left standing,
        -- because a deferral pointing at a decision already made differently is worse than
        -- a stale one: it reads as the plan.
        --
        -- `level` is 1 and not NULL. It was NULL until 2026-09-01, which duck_blocks_validate
        -- rejects outright: "level is NULL; every element carries an explicit structural
        -- depth". Nothing here objected because there was no .toml or .yaml fixture, so the
        -- only two branches in this file that build a block by hand were also the only two
        -- the test suite never read. This is the same defect duck_block_utils records
        -- against duckdb_webbed, whose metadata blocks carried a NULL level for three major
        -- spec versions -- and for the same reason: the element a producer synthesises
        -- itself is the one no reader test covers.
        --
        -- THE BLOB IS KEPT VERBATIM. These parsed the file -- parse_toml(), yaml_to_json()
        -- -- and emitted the result as JSON. Teague's ruling, now spec 6.2: a `metadata`
        -- blob is "a verbatim blob you must not reinterpret", and parsing full YAML or
        -- TOML in this extension violates panduck's isolation.
        --
        -- The dependency is the concrete cost, and it was severe: each branch called
        -- panduck_ensure_extension() and ERRORED without it, so panduck could not read a
        -- .toml file AT ALL unless a third-party extension was installed -- a hard
        -- dependency acquired purely to do work the vocabulary does not want done. Now it
        -- is read_text and nothing else.
        --
        -- role='document' rather than 'frontmatter': the distinction is STRUCTURAL, not
        -- about file extension. Frontmatter PRECEDES a body; here the blob IS the whole
        -- document and there is no body. A .yaml file read whole is `document` even though
        -- a frontmatter block is also YAML.
        --
        -- encoding carries the syntax, and source_type is deliberately GONE. It was
        -- recording 'toml', which `encoding` now says properly -- ENCODING_TOML was
        -- declared for this case. source_type stays for what encoding cannot express, such
        -- as `generic`'s original type name. Two fields saying one thing is how they drift
        -- apart.
        --
        -- These values are string literals because this is a raw SQL macro body and the
        -- vocabulary's C++ constants cannot be interpolated into it -- so the drift check,
        -- which works by finding constant USAGE, is blind to them. That is the same hole
        -- duck_block_utils just closed on its own `role` literals. The guard here is
        -- test/sql/reader_registry.test, which asserts these against
        -- duck_block_encoding_names() and the declared role, not against a copy.
        WHEN panduck_resolved_format(src::VARCHAR, format) = 'toml'
            THEN 'SELECT ''block'' AS kind, ''metadata'' AS element_type, ' ||
                 'content AS content, 1 AS level, ' ||
                 '''toml'' AS encoding, MAP {''role'': ''document''} AS attributes, ' ||
                 '0 AS element_order' ||
                 CASE WHEN filename THEN ', ' || panduck_quote(src::VARCHAR) || ' AS filename' ELSE '' END ||
                 ' FROM read_text(' || panduck_quote(src::VARCHAR) || ')'

        WHEN panduck_resolved_format(src::VARCHAR, format) = 'yaml'
            THEN 'SELECT ''block'' AS kind, ''metadata'' AS element_type, ' ||
                 'content AS content, 1 AS level, ' ||
                 '''yaml'' AS encoding, MAP {''role'': ''document''} AS attributes, ' ||
                 '0 AS element_order' ||
                 CASE WHEN filename THEN ', ' || panduck_quote(src::VARCHAR) || ' AS filename' ELSE '' END ||
                 ' FROM read_text(' || panduck_quote(src::VARCHAR) || ')'

        -- ONE ZIM ARTICLE IS A DOCUMENT. zim://<archive>.zim/<path> resolves through the
        -- zim extension to the article's HTML, which then reads exactly like any other
        -- HTML -- so this branch composes the two extensions rather than adding a reader.
        --
        -- The archive ends at `.zim`, which is what separates it from the article path: an
        -- archive may itself live under directories, so splitting on the first slash would
        -- take `wiki.zim` out of `zim://books/wiki.zim/A/Page` and leave `books`.
        WHEN panduck_resolved_format(src::VARCHAR, format) = 'zim_article'
            THEN CASE WHEN panduck_ensure_extension('zim') AND panduck_ensure_extension('webbed')
                 THEN 'SELECT ' || panduck_block_cols() ||
                      CASE WHEN filename THEN ', ' || panduck_quote(src::VARCHAR) || ' AS filename' ELSE '' END ||
                      ' FROM (SELECT unnest(html_to_duck_blocks(zim_get_content(' ||
                      panduck_quote(substr(src::VARCHAR, 7, position('.zim' IN src::VARCHAR) - 3)) || ', ' ||
                      panduck_quote(substr(src::VARCHAR, position('.zim' IN src::VARCHAR) + 5)) ||
                      ')::VARCHAR)) AS b)'
                 ELSE error('panduck: zim:// needs the zim and webbed extensions') END

        -- A ZIM ARCHIVE IS NOT A DOCUMENT, and this refuses it with the reason.
        --
        -- duckdb_zim emits its own schema and has no duck_block awareness, so there is
        -- nothing to route to: a .zim holds thousands of articles and "read it as a
        -- document" has no answer. The zim extension indexes the archive, searches it, and
        -- resolves a single article -- which IS a document, and reaches panduck as HTML.
        --
        -- An error naming the alternative beats both silence and a plausible wrong answer.
        --
        -- src::VARCHAR IS COALESCED (round-2 error() audit): reachable with a NULL src via
        -- read_panduck_doc(NULL, format := 'zim'), same shape as the 'data' guard above.
        WHEN panduck_resolved_format(src::VARCHAR, format) = 'zim'
            THEN error('panduck: ' || coalesce(src::VARCHAR, '<NULL>') ||
                       ' is a ZIM archive -- a corpus of many ' ||
                       'articles, not one document. Use the zim extension to index or ' ||
                       'search it, and read a single article once resolved.')

        -- Anything unclaimed falls through to source code. The exclusion rule is BY
        -- CONSTRUCTION: .md is in the registry, so it can never arrive here.
        -- sitting_duck's ast_to_blocks is a TABLE MACRO emitting (file_path,
        -- element_order, block STRUCT(...)) -- a third output shape, neither flat columns
        -- nor LIST(duck_block). It unpacks by name like the LIST branches do.
        --
        -- KNOWN LIMITATION. Autoloading mid-statement is governed by TWO effects that
        -- compose, both measured:
        --
        --   1. BIND TIME. A statement binds fully before it executes, so anything it
        --      names DIRECTLY must already exist -- panduck_ensure_extension runs during
        --      execution, too late. This is why every branch here goes through query():
        --      query() binds its inner SQL at execution, after the ensure has run.
        --        CASE WHEN ensure('markdown') THEN md_to_html('# H') END  -> Catalog Error
        --        query(CASE WHEN ensure('markdown') THEN '<that sql>' END) -> works
        --
        --   2. CATALOG VISIBILITY. Even inside query(), a MACRO created by the load is
        --      not visible, while a C++ function is:
        --        read_markdown_blocks (C++ table function) -> resolves first call
        --        md_to_html           (C++ scalar)         -> resolves first call
        --        ast_to_blocks        (table macro)        -> does NOT; second call works
        --
        -- ast_to_blocks is a macro, so the first code-format read in a fresh session
        -- fails and the second succeeds. Eagerly loading sitting_duck whenever panduck
        -- loads would fix it at the cost of pulling tree-sitter into every .rtf read.
        -- LOAD sitting_duck once, or call twice.
        -- Guarded on format_for IS NULL rather than a bare ELSE. A catch-all would
        -- swallow any format the registry CLAIMS but this CASE has no branch for,
        -- routing it to sitting_duck and returning a parse tree instead of a document --
        -- silently wrong rather than loudly missing. That is precisely how doc_search
        -- silently degraded md/html/blocks/pandoc to text in duck_block_utils, and it is
        -- how .yaml behaved here until this branch existed.
        -- src::VARCHAR IS COALESCED BELOW (round-2 error() audit): this branch is reachable
        -- with a NULL src through its own first clause -- read_panduck_doc(NULL) with the
        -- default format := 'auto' satisfies (format_for(NULL) IS NULL AND
        -- nullif('auto','auto') IS NULL), both true, independent of sitting_duck being
        -- installed. Without the coalesce, a fresh session without sitting_duck would
        -- concatenate NULL and error(NULL) would silently return NULL instead of raising.
        WHEN (panduck_format_for(src::VARCHAR) IS NULL AND nullif(format, 'auto') IS NULL)
             OR panduck_resolved_format(src::VARCHAR, format) = 'code'
            THEN CASE WHEN panduck_ensure_extension('sitting_duck')
             THEN 'SELECT ' || panduck_block_cols() ||
                  CASE WHEN filename THEN ', ' || panduck_quote(src::VARCHAR) || ' AS filename' ELSE '' END ||
                  ' FROM (SELECT block AS b FROM ast_to_blocks(' || panduck_quote(src::VARCHAR) || '))'
             ELSE error('panduck: no reader for ' || coalesce(src::VARCHAR, '<NULL>') ||
                        ' and sitting_duck (the fallback) is not installed') END

        -- src::VARCHAR IS COALESCED HERE TOO (round-2 error() audit): reachable with a NULL
        -- src whenever an explicit, unrecognised `format` is also given -- e.g.
        -- read_panduck_doc(NULL, format := 'bogus') skips every WHEN above (each compares
        -- against a specific resolved format that 'bogus' never matches) and lands here.
        -- panduck_resolved_format(...) itself is provably non-NULL by this point: were it
        -- NULL, that would require format = 'auto' AND format_for(src::VARCHAR) IS NULL,
        -- which is exactly the fallback branch's own first clause above -- so anything
        -- reaching this final ELSE already has a non-NULL resolved format. src::VARCHAR
        -- does not have that guarantee, hence the coalesce.
        -- AN EXPLICIT format := NAMING A REGISTERED READER, for a path whose extension
        -- says something else or nothing (a file fetched under a temporary name). Every
        -- branch above keys the registered readers by EXTENSION, so before 2026-11-23
        -- read_panduck_doc('page', format := 'html') landed in the ELSE below. LAST on
        -- purpose: every special-cased format above (pandoc, pdf, toml, yaml, zim, code)
        -- keeps its own branch. The policy gate above already checked the format named.
        -- attributes and reader_params were refused above for anything not routed
        -- through panduck_read_arms_opt, so this branch passes neither.
        WHEN nullif(format, 'auto') IS NOT NULL AND panduck_reader_function_for_format(format) IS NOT NULL
            THEN CASE WHEN panduck_reader_extension_for_format(format) IS NULL
                      OR panduck_ensure_extension(panduck_reader_extension_for_format(format))
                 THEN 'SELECT *' ||
                      CASE WHEN filename THEN ', ' || panduck_quote(src::VARCHAR) || ' AS filename' ELSE '' END ||
                      ' FROM ' || panduck_reader_function_for_format(format) || '(' ||
                      panduck_quote(src::VARCHAR) || ')'
                 ELSE error('panduck: ' || src::VARCHAR || ' needs the ' ||
                            panduck_reader_extension_for_format(format) || ' extension') END

        ELSE error('panduck: ' || coalesce(src::VARCHAR, '<NULL>') || ' resolves to format ''' ||
                   panduck_resolved_format(src::VARCHAR, format) ||
                   ''' but read_panduck_doc has no branch for it -- the registry claims ' ||
                   'the format and dispatch does not handle it. This is a panduck bug.')
    END
, expand_embedded, filename)
)
)SQL"};

// read_panduck_table -- duckeye's --raw. DuckDB's replacement scan already
// reads csv, parquet, json and xlsx from a bare path, so mostly this gets out
// of the way.
//! read_pdf_blocks -- the public name, gating on the `pdf` extension FIRST.
//!
//! Answers in panduck's own words when the dependency is absent, in the same
//! wording read_panduck_doc uses for the same condition, so the two cannot
//! disagree about a missing extension. Issue #25.
//!
//! `pages` IS RENDERED WITHOUT panduck_quote, deliberately: that helper
//! coalesces NULL to
//! '', which would silently turn `pages := NULL` into the valid empty default
//! and lose the named "pages must be N or N-M" refusal the impl raises. NULL is
//! passed through as the literal NULL instead.
const DefaultTableMacro READ_PDF_BLOCKS_MACRO = {DEFAULT_SCHEMA,
                                                 "read_pdf_blocks",
                                                 {"src", nullptr},
                                                 {{"pages", "''"}, {nullptr, nullptr}},
                                                 R"SQL(
SELECT * FROM query(
    CASE WHEN panduck_ensure_extension('pdf')
    THEN 'SELECT * FROM panduck_pdf_blocks_impl(' || panduck_quote(src) ||
         ', pages := ' || CASE WHEN pages IS NULL THEN 'NULL' ELSE panduck_quote(pages) END || ')'
    ELSE error('panduck: pdf needs the pdf extension (INSTALL pdf FROM community; LOAD pdf)')
    END
)
)SQL"};

//! panduck_dependencies() -- which OTHER extensions panduck needs, and whether
//! you have them.
//!
//! ISSUE #25 GENERALISED. A user hit a missing `pdf` and got a catalog error
//! naming a function they never typed. Every entry point now answers that in
//! panduck's own words, but a named error still only arrives AFTER you try
//! something. This is the surface for asking BEFORE, and for asking in SQL
//! rather than reading prose in a README.
//!
//! WHY PANDUCK NEEDS THIS MORE THAN ITS SIBLINGS: it gates on eight of them --
//! markdown, webbed, pdf, zim, toml, yaml, json, excel -- plus duck_block_utils
//! for the doc_* family. The registry already knows every one of those, because
//! dispatch reads `reader_ext` to decide what to load. So this is DERIVED from
//! the same rows dispatch uses rather than a hand-kept list that can drift from
//! what the code actually requires.
//!
//! `installed` and `loaded` come from duckdb_extensions() rather than from
//! panduck_ensure_extension, deliberately: ensure_extension LOADS as a side
//! effect, and a report that changes the thing it reports on is a bad report.
const DefaultTableMacro DEPENDENCIES_MACRO = {DEFAULT_SCHEMA,
                                              "panduck_dependencies",
                                              {nullptr},
                                              {{nullptr, nullptr}},
                                              R"SQL(
WITH needed AS (
    SELECT reader_ext AS extension, string_agg(DISTINCT format, ', ' ORDER BY format) AS required_for
    FROM panduck_reader_registry()
    -- 'core' AND 'panduck' ARE EXCLUDED because neither is something a user installs:
    -- 'core' is DuckDB's own csv/parquet/json readers, always present, and it reported
    -- installed=false because duckdb_extensions() has no row by that name -- a dependency
    -- listed as missing that can never be satisfied is worse than not listing it.
    WHERE reader_ext IS NOT NULL AND reader_ext <> '' AND reader_ext NOT IN ('panduck', 'core')
    GROUP BY reader_ext
    UNION ALL
    -- NOT A READER, so it has no registry row -- but doc_toc, doc_sections and doc_render
    -- (text output) call its functions by name at runtime and fail without it. The list is every
    -- function that checks for it with panduck_ensure_extension('duck_block_utils'). Listing only reader_ext would have
    -- reported panduck as needing nothing for its own doc_* namespace.
    SELECT 'duck_block_utils', 'doc_render, doc_sections, doc_toc'
)
SELECT n.extension,
       n.required_for,
       coalesce(e.installed, false) AS installed,
       coalesce(e.loaded, false) AS loaded
FROM needed n
LEFT JOIN duckdb_extensions() e ON e.extension_name = n.extension
ORDER BY coalesce(e.installed, false), n.extension
)SQL"};

const DefaultTableMacro READ_TABLE_MACRO = {DEFAULT_SCHEMA,
                                            "read_panduck_table",
                                            {"src", nullptr},
                                            {{nullptr, nullptr}},
                                            R"SQL(
SELECT * FROM query(
    CASE
        -- POLICY, SAME AS read_panduck_doc. This macro honoured none of it: with
        -- panduck_disabled_readers='toml', read_panduck_doc refused and
        -- read_panduck_table('x.toml') still returned its row. Measured. It routes
        -- through panduck_reader_function_for to registered TABLE readers too, so it is
        -- a second door onto the same content for exactly the embedder these settings
        -- exist for -- and a control that reads as protection while being walked around
        -- is worse than no control.
        WHEN NOT panduck_reader_enabled(panduck_policy_format(src::VARCHAR, 'auto'))
            THEN error('panduck: reader for format ''' ||
                       panduck_policy_format(src::VARCHAR, 'auto') ||
                       ''' is disabled (see panduck_enabled_readers and panduck_disabled_readers)')
        -- THE EXTENSION-NULL CHECK IS HOISTED (round-2 error() audit), the same fix as
        -- READ_DOC_MACRO's generic branch and panduck_read_arms: panduck_register_table_reader
        -- shares RegisterBind with the doc-reader registration and accepts an empty
        -- reader_ext the same way, so panduck_reader_extension_for(src) can answer NULL here
        -- too. Without the hoist, panduck_ensure_extension(NULL) answers NULL, the ELSE
        -- concatenates that NULL into the message, and error(NULL) silently returns NULL
        -- instead of raising. src itself is guaranteed non-NULL whenever this WHEN selects:
        -- panduck_reader_function_for(NULL) answers NULL, which fails the IS NOT NULL half.
        WHEN panduck_reader_kind_for(src) = 'table' AND panduck_reader_function_for(src) IS NOT NULL
            THEN CASE WHEN panduck_reader_extension_for(src) IS NULL
                      OR panduck_ensure_extension(panduck_reader_extension_for(src))
                 THEN 'SELECT * FROM ' || panduck_reader_function_for(src) ||
                      '(' || panduck_quote(src) || ')'
                 ELSE error('panduck: ' || src || ' needs the ' ||
                            panduck_reader_extension_for(src) || ' extension') END
        WHEN panduck_format_for(src) = 'toml'
            THEN CASE WHEN panduck_ensure_extension('toml')
                 THEN 'SELECT parse_toml(content) AS toml FROM read_text(' || panduck_quote(src) || ')'
                 ELSE error('panduck: toml needs the toml extension') END
        -- DuckDB's replacement scan reads csv/parquet/json/xlsx from a bare path, but
        -- only once the extension providing the format is loaded. Ensure it first:
        -- 'core' names no loadable extension, and ensure returns false harmlessly there.
        ELSE CASE WHEN panduck_reader_extension_for(src) IS NULL
                    OR panduck_reader_extension_for(src) = 'core'
                    OR panduck_ensure_extension(panduck_reader_extension_for(src))
             THEN 'SELECT * FROM ' || panduck_quote(src)
             ELSE error('panduck: ' || src || ' needs the ' ||
                        panduck_reader_extension_for(src) || ' extension') END
    END
)
)SQL"};

const char DOC_KIND[] = "doc";
const char TABLE_KIND[] = "table";

// panduck_glob(pattern) -- expand a filesystem pattern to a sorted list of
// paths.
//
// WHY THIS EXISTS IN C++ AT ALL, since one new primitive in a design that is
// otherwise macro SQL deserves a reason. DuckDB's `glob` is a TABLE function,
// and dispatch cannot consume a table function: a table function's arguments
// must be LITERALS, so `LATERAL read_odt_blocks(g.file)` is refused ("does not
// support lateral join column parameters") and `query((SELECT ... FROM
// glob(...)))` is refused ("Table function cannot contain subqueries"). A
// SCALAR returning a list can be consumed by the scalar expression that builds
// dispatch's SQL string. That is the entire reason.
//
// Sorted, because the UNION ALL built from this must be deterministic across
// runs and platforms; the file system's enumeration order is not.
//
// Empty list rather than an error when nothing matches: the primitive stays
// neutral and read_panduck_doc owns the policy, so the raise has exactly one
// site.
void PanduckGlobFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = panduck::ClientContextOf(state);
	auto &fs = FileSystem::GetFileSystem(context);
	UnifiedVectorFormat input;
	args.data[0].ToUnifiedFormat(input);
	auto patterns = UnifiedVectorFormat::GetData<string_t>(input);
	for (idx_t i = 0; i < args.size(); i++) {
		auto idx = input.sel->get_index(i);
		if (!input.validity.RowIsValid(idx)) {
			result.SetValue(i, Value(LogicalType::LIST(LogicalType::VARCHAR)));
			continue;
		}
		auto files = fs.GlobFiles(patterns[idx].GetString(), FileGlobOptions::ALLOW_EMPTY);
		std::vector<std::string> paths;
		paths.reserve(files.size());
		for (auto &f : files) {
			paths.push_back(f.path);
		}
		std::sort(paths.begin(), paths.end());
		vector<Value> out;
		out.reserve(paths.size());
		for (auto &p : paths) {
			out.push_back(Value(p));
		}
		result.SetValue(i, Value::LIST(LogicalType::VARCHAR, std::move(out)));
	}
}

} // namespace

namespace readers {
void RequireReaderEnabled(ClientContext &context, const char *format) {
	if (!ReaderFormatEnabled(context, format)) {
		throw InvalidInputException("panduck: reader for format '%s' is disabled "
		                            "(see panduck_enabled_readers and panduck_disabled_readers)",
		                            format);
	}
}

unique_ptr<FileHandle> OpenFileThroughVFS(ClientContext &context, const std::string &path, const char *function_name) {
	// GetFileSystem(context), not a LocalFileSystem: this is the whole point. The
	// client's registered filesystems -- httpfs, s3, an encrypted or in-memory one
	// -- are reachable only through the context's FileSystem.
	auto &fs = FileSystem::GetFileSystem(context);
	// OPEN FIRST, and let the open decide. FileExists() does not answer "does this
	// path exist" -- it answers "is there an existing REGULAR file here", and it is
	// false for a FIFO, a character device and /dev/stdin, every one of which
	// OpenFile reads happily (DuckDB's own read_text('/dev/stdin') works). Gating on
	// it told a caller piping a document through /dev/stdin that its file was "not
	// found", which is the ONE case the header says that message is reserved for --
	// so the check contradicted the contract it was written to implement. duckeye
	// pipes every pandoc-mediated format that way, so rst, man, docx, odt, epub,
	// org, tex, rtf, textile, mediawiki and ipynb all failed at once.
	try {
		return fs.OpenFile(path, FileOpenFlags::FILE_FLAGS_READ);
	} catch (const std::exception &) {
		// Ask about absence only once the open has already failed, so the two
		// documented cases keep their distinct messages: a path that is not there
		// gets "file not found"; a path that is there but will not open -- no read
		// permission, a remote that answers then dies -- rethrows DuckDB's own
		// error, naming the actual cause. That is the precision note in the header,
		// preserved; what changes is that "not a regular file" is no longer
		// mistaken for "not there".
		if (!fs.FileExists(path)) {
			throw IOException("%s: file not found: %s", function_name, path);
		}
		throw;
	}
}

std::string ReadFileThroughVFS(ClientContext &context, const std::string &path, const char *function_name) {
	// THE OPEN IS SHARED WITH THE CONTAINER READERS (issue #120 step 2), so the
	// "file not found" check, its wording and its exception type have one home.
	// GetFileSystem is looked up again here rather than threaded out of the helper:
	// it is an accessor on the context, not an open, and returning it alongside the
	// handle would widen the helper's shape for nothing.
	auto handle = OpenFileThroughVFS(context, path, function_name);
	auto &fs = FileSystem::GetFileSystem(context);
	// READ TO EOF rather than trusting GetFileSize. This was the second half of the
	// same bug: a pipe reports size 0, so the sized single Read returned an EMPTY
	// document for /dev/stdin even once the open above stopped refusing it -- which
	// would have looked like a parse failure rather than an unread stream. A regular
	// file costs one extra zero-length Read at the end and is otherwise unchanged.
	std::string data;
	char buffer[1 << 16];
	while (true) {
		auto read = fs.Read(*handle, buffer, static_cast<int64_t>(sizeof(buffer)));
		if (read <= 0) {
			break;
		}
		data.append(buffer, static_cast<size_t>(read));
	}
	return data;
}

FileHandleSource::FileHandleSource(FileHandle &handle_p) : handle(handle_p), size(0), name(handle_p.GetPath()) {
	// SIZE CACHED AT CONSTRUCTION, because Size() is const and GetFileSize() is
	// not -- ::panduck::FileSource caches it in its constructor for the same
	// reason. The FileSystem comes off the handle rather than being passed in, so
	// a caller needs nothing but the handle it already has.
	//
	// THE int64_t FORM IS USED ON PURPOSE. FileSystem::GetFileSize(FileHandle &)
	// returns -1 on error, where FileHandle::GetFileSize() NumericCasts that same
	// -1 into an idx_t and throws doing it. A ByteSource constructor that threw
	// would be the wrong shape twice over: FileSource's never does, and the whole
	// class exists to keep errors out of the callback path. So: -1 becomes a size
	// of 0, and byte_source.hpp already rules that a size of 0 is a REPORT --
	// mz_zip_reader_init simply refuses an archive that small.
	try {
		int64_t file_size = handle.file_system.GetFileSize(handle);
		if (file_size > 0) {
			size = static_cast<uint64_t>(file_size);
		}
	} catch (...) {
		size = 0;
	}
}

uint64_t FileHandleSource::Size() const {
	return size;
}

size_t FileHandleSource::Read(void *buffer, size_t nr_bytes, uint64_t offset) {
	if (nr_bytes == 0 || offset >= size) {
		// PAST THE END IS A SHORT READ OF ZERO, not a failure -- miniz probes
		// beyond the end of a truncated archive while hunting for the central
		// directory, and MemorySource answers that probe the same way.
		return 0;
	}
	// CLAMPED TO THE CACHED SIZE BEFORE THE CALL, and this is load-bearing rather
	// than tidy. DuckDB's positional read is documented "Read exactly nr_bytes...
	// Fails if nr_bytes could not be read" and returns void -- it THROWS on a
	// short read rather than reporting one. miniz asks for more than remains, so
	// without this clamp an ordinary end-of-archive probe would raise, be caught
	// below, and report 0 bytes where the bytes were really there. Clamping turns
	// the normal case back into a plain successful read.
	uint64_t available = size - offset;
	size_t n = static_cast<uint64_t>(nr_bytes) < available ? nr_bytes : static_cast<size_t>(available);
	try {
		handle.Read(buffer, static_cast<idx_t>(n), static_cast<idx_t>(offset));
		return n;
	} catch (...) {
		// The message is kept (SetFailed) so the tail can raise the transport cause
		// instead of the container's NOT_A_ZIP verdict; see ByteSource::Failed().
		// Not narrowed: only the message is read, from std::exception when it is one.
		try {
			throw;
		} catch (const std::exception &ex) {
			SetFailed(ex.what());
		} catch (...) {
			SetFailed("unknown error");
		}
		// THE BOUNDARY CATCH THE CONTRACT REQUIRES. See the class comment: this
		// call returns through a C callback frame inside miniz, and
		// ByteSource::Read is must-not-throw-but-not-noexcept so that a failure
		// here is a reportable error rather than std::terminate.
		//
		// `catch (...)`, not a list of types, because the set of things an
		// arbitrary registered filesystem can throw is not ours to enumerate --
		// httpfs alone raises on a 403, on a connection reset and on retry
		// exhaustion, and a filesystem registered by some future extension owes us
		// no particular hierarchy.
		//
		// THE CAUSE SURVIVES through Failed()/Error() (issue #135): the only channel
		// back through miniz is a byte count, so the message goes on the source and
		// the tail reads it before it translates the container status.
		return 0;
	}
}

const std::string &FileHandleSource::Name() const {
	return name;
}
} // namespace readers

static void RegisterScalarWithDesc(ExtensionLoader &loader, ScalarFunction fn, const vector<string> &params,
                                   const string &desc_str, const vector<string> &examples) {
	CreateScalarFunctionInfo info(std::move(fn));
	info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
	FunctionDescription desc;
	desc.parameter_names = params;
	desc.description = desc_str;
	desc.examples = examples;
	desc.categories = {"panduck"};
	info.descriptions.push_back(desc);
	loader.RegisterFunction(std::move(info));
}

static void RegisterTableWithDesc(ExtensionLoader &loader, TableFunction fn, const vector<string> &params,
                                  const string &desc_str, const vector<string> &examples) {
	CreateTableFunctionInfo info(std::move(fn));
	info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
	FunctionDescription desc;
	desc.parameter_names = params;
	desc.description = desc_str;
	desc.examples = examples;
	desc.categories = {"panduck"};
	info.descriptions.push_back(desc);
	loader.RegisterFunction(std::move(info));
}

void RegisterReaderRegistry(ExtensionLoader &loader) {
	RegisterScalarWithDesc(
	    loader,
	    ScalarFunction("panduck_ensure_extension", {LogicalType::VARCHAR}, LogicalType::BOOLEAN, EnsureExtensionFun),
	    {"ext_name"}, "Ensure that a required DuckDB extension is loaded.", {"panduck_ensure_extension('fts')"});

	RegisterScalarWithDesc(
	    loader,
	    ScalarFunction("panduck_function_exists", {LogicalType::VARCHAR}, LogicalType::BOOLEAN, FunctionExistsFun),
	    {"function_name"}, "Check if a scalar or table function exists in the catalog.",
	    {"panduck_function_exists('read_docx_blocks')"});

	RegisterScalarWithDesc(
	    loader,
	    ScalarFunction("panduck_glob", {LogicalType::VARCHAR}, LogicalType::LIST(LogicalType::VARCHAR), PanduckGlobFun),
	    {"pattern"}, "Glob files matching pattern.", {"panduck_glob('docs/*.docx')"});

	RegisterScalarWithDesc(loader,
	                       ScalarFunction("panduck_format_for", {LogicalType::VARCHAR}, LogicalType::VARCHAR,
	                                      RegistryFieldFun<Field::FORMAT>),
	                       {"path_or_uri"}, "Return the document format name for a file path or URI.",
	                       {"panduck_format_for('doc.docx')"});

	RegisterScalarWithDesc(loader,
	                       ScalarFunction("panduck_reader_function_for", {LogicalType::VARCHAR}, LogicalType::VARCHAR,
	                                      RegistryFieldFun<Field::FUNCTION>),
	                       {"path_or_uri"}, "Return the reader table function name that handles a file path or URI.",
	                       {"panduck_reader_function_for('doc.docx')"});

	RegisterScalarWithDesc(loader,
	                       ScalarFunction("panduck_reader_function_for_format", {LogicalType::VARCHAR},
	                                      LogicalType::VARCHAR, FormatFieldFun<Field::FUNCTION>),
	                       {"format"}, "Return the reader table function for a document format name.",
	                       {"panduck_reader_function_for_format('docx')"});

	RegisterScalarWithDesc(loader,
	                       ScalarFunction("panduck_reader_extension_for_format", {LogicalType::VARCHAR},
	                                      LogicalType::VARCHAR, FormatFieldFun<Field::READER_EXT>),
	                       {"format"}, "Return the extension a document format's reader needs, or NULL.",
	                       {"panduck_reader_extension_for_format('html')"});

	RegisterScalarWithDesc(loader,
	                       ScalarFunction("panduck_reader_extension_for", {LogicalType::VARCHAR}, LogicalType::VARCHAR,
	                                      RegistryFieldFun<Field::READER_EXT>),
	                       {"path_or_uri"}, "Return the required extension name to read a file path or URI.",
	                       {"panduck_reader_extension_for('doc.docx')"});

	RegisterScalarWithDesc(loader,
	                       ScalarFunction("panduck_reader_kind_for", {LogicalType::VARCHAR}, LogicalType::VARCHAR,
	                                      RegistryFieldFun<Field::KIND>),
	                       {"path_or_uri"}, "Return the reader kind ('doc' or 'table') for a file path or URI.",
	                       {"panduck_reader_kind_for('doc.docx')"});

	// What panduck NATIVELY calls this extension, from the frozen map. Policy
	// consults this FIRST so a re-registration cannot rename a source out of a
	// denylist.
	RegisterScalarWithDesc(
	    loader,
	    ScalarFunction("panduck_builtin_format_for", {LogicalType::VARCHAR}, LogicalType::VARCHAR, BuiltinFormatFun),
	    {"path_or_uri"}, "Return the native builtin format name for a file path or URI.",
	    {"panduck_builtin_format_for('doc.docx')"});

	// The registry KEY the source matched ('.odt', 'zim://'). Exposed so policy
	// can name an entry that has no format -- see panduck_policy_format.
	RegisterScalarWithDesc(loader,
	                       ScalarFunction("panduck_registry_key_for", {LogicalType::VARCHAR}, LogicalType::VARCHAR,
	                                      RegistryFieldFun<Field::EXT>),
	                       {"path_or_uri"}, "Return the registry match key for a file path or URI.",
	                       {"panduck_registry_key_for('doc.docx')"});

	RegisterScalarWithDesc(
	    loader, ScalarFunction("panduck_can_read", {LogicalType::VARCHAR}, LogicalType::BOOLEAN, CanReadFun),
	    {"path_or_uri"}, "Check if panduck can read a given file path or URI.", {"panduck_can_read('doc.docx')"});

	// SPECIAL_HANDLING, and it is load-bearing rather than a formality. Under
	// DuckDB's default the executor short-circuits any row with a NULL argument
	// to NULL without calling the function at all -- so panduck_read_arms, which
	// delegates with a NULL intent because it is asking for nothing, rendered
	// NULL, concatenated NULL through the whole arm, and array_to_string dropped
	// it: every single-path read produced no SQL. This function defines its own
	// NULL behaviour (a NULL VALUE means "nothing requested" and renders '') and
	// has to be told it may see one.
	ScalarFunction option_for("panduck_reader_option_for",
	                          {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}, LogicalType::VARCHAR,
	                          ReaderOptionForFun);
	// THROUGH THE COMPAT SHIM, whose own comment says to call it rather than
	// either spelling. Written as a direct member assignment, this compiled
	// against the v1.5.5 pin and BROKE THE v2.0 CANARY -- v2.0 moved
	// null_handling behind SetNullHandling() as part of encapsulating function
	// properties:
	//
	//     error: 'class duckdb::ScalarFunction' has no member named
	//     'null_handling'
	//
	// The canary is advisory and only runs on push to main and dispatch, so it
	// reported this hours after the merge -- and community-extensions builds
	// every release PR against v2.0 with no per-extension opt-out, so it would
	// have been red there too.
	panduck::SetNullHandling(option_for, FunctionNullHandling::SPECIAL_HANDLING);
	// FALLIBLE, like render_params below: both raise InvalidInputException on a
	// request they refuse. DuckDB v2.0.0 turns an execution error from a function
	// not marked SetFallible() into an INTERNAL error -- which failed the
	// community-extensions v2.0.0 build of 0.6.3 at multidoc.test:568. See the
	// note above the pandoc writers in pandoc_block_convert.cpp.
	option_for.SetFallible();
	RegisterScalarWithDesc(loader, option_for, {"format", "option_name", "intent"},
	                       "Look up a reader configuration option for a given format.",
	                       {"panduck_reader_option_for('docx', 'toc', NULL)"});

	ScalarFunction render_params("panduck_render_params",
	                             {LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR)}, LogicalType::VARCHAR,
	                             RenderParamsFun);
	render_params.SetFallible();
	RegisterScalarWithDesc(loader, render_params, {"params_map"},
	                       "Render named parameters map into SQL argument string.",
	                       {"panduck_render_params(MAP {'opt': 'val'})"});

	TableFunction registry("panduck_reader_registry", {}, RegistryScan, RegistryBind, RegistryGlobalState::Init);
	RegisterTableWithDesc(loader, registry, {}, "Return the table of all registered format readers and handlers.",
	                      {"SELECT * FROM panduck_reader_registry()"});

	auto list_of_varchar = LogicalType::LIST(LogicalType::VARCHAR);
	// The option row's shape is DECLARED here, so DuckDB casts whatever the
	// caller wrote to it before RegisterBind sees it.
	//
	// WHAT THAT CAST ACTUALLY DOES, measured rather than assumed -- an earlier
	// version of this comment claimed a missing or misspelled field became "a
	// bind error naming the field", and that is FALSE. DuckDB casts a struct BY
	// NAME: fields written in any order land correctly ({arg_type, arg, param,
	// value, intent} registers fine), and a field that is absent or misspelled is
	// filled with NULL rather than refused. So a misspelled `parm:` reaches
	// RegisterBind as param = NULL. It is caught there -- every field is required
	// and NULL is refused -- but the cast is not what catches it, and a comment
	// that misdescribes a security check is worse than none, because the next
	// person trusts it instead of testing it.
	//
	// The by-name read in RegisterBind is therefore belt-and-braces rather than
	// the thing standing between a reordered declaration and a mis-assigned
	// `param`; both hold today.
	auto option_list = LogicalType::LIST(LogicalType::STRUCT({{"intent", LogicalType::VARCHAR},
	                                                          {"value", LogicalType::VARCHAR},
	                                                          {"param", LogicalType::VARCHAR},
	                                                          {"arg", LogicalType::VARCHAR},
	                                                          {"arg_type", LogicalType::VARCHAR}}));
	// POLICY SETTINGS, registered before the functions they gate. Defaults
	// preserve today's behaviour exactly -- see the note on
	// readers::SETTING_ALLOW_REGISTRATION.
	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	config.AddExtensionOption(readers::SETTING_ALLOW_REGISTRATION,
	                          "Allow panduck_register_doc_reader/panduck_register_table_reader to add "
	                          "readers at runtime",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(true));
	config.AddExtensionOption(readers::SETTING_ENABLED_READERS,
	                          "Comma-separated allowlist of reader FORMATS ('*' "
	                          "for all). Applied before "
	                          "panduck_disabled_readers",
	                          LogicalType::VARCHAR, Value("*"));
	config.AddExtensionOption(readers::SETTING_DISABLED_READERS,
	                          "Comma-separated denylist of reader FORMATS, applied after "
	                          "panduck_enabled_readers. 'code' turns off the fallback that returns a "
	                          "parse tree for sources no reader claimed",
	                          LogicalType::VARCHAR, Value(""));
	RegisterScalarWithDesc(loader,
	                       ScalarFunction("panduck_reader_enabled", {LogicalType::VARCHAR}, LogicalType::BOOLEAN,
	                                      readers::ReaderEnabledFun),
	                       {"format"}, "Check if the reader for a specified format is currently enabled.",
	                       {"panduck_reader_enabled('docx')"});

	TableFunction reg_doc("panduck_register_doc_reader", {LogicalType::VARCHAR, LogicalType::VARCHAR, list_of_varchar},
	                      RegisterScan, RegisterBind<DOC_KIND>, RegisterGlobalState::Init);
	panduck::AddNamedParameter(reg_doc, "options", option_list);
	RegisterTableWithDesc(loader, reg_doc, {"format", "function_name", "extensions"},
	                      "Register a custom document block reader for a file format or extension.",
	                      {"SELECT * FROM panduck_register_doc_reader('custom', 'read_custom', "
	                       "['.custom'])"});

	for (auto *tm : {&READ_DOC_MACRO,
	                 &READ_TABLE_MACRO,
	                 &DOC_TOC_ONE_MACRO,
	                 &DOC_TOC_MANY_MACRO,
	                 &DOC_TOC_MACRO,
	                 &DEPENDENCIES_MACRO,
	                 &READ_PDF_BLOCKS_IMPL_MACRO,
	                 &READ_PDF_BLOCKS_MACRO,
	                 &DOC_SECTION_ONE_MACRO,
	                 &DOC_SECTION_MANY_MACRO,
	                 &DOC_SECTION_MACRO,
	                 &DOC_CONTAINER_MACRO,
	                 &DOC_SEARCH_SECTIONS_ONE_MACRO,
	                 &DOC_SEARCH_SECTIONS_MANY_MACRO,
	                 &DOC_SEARCH_SECTIONS_MACRO,
	                 &DOC_SECTION_BLOCKS_MACRO,
	                 &DOC_SEARCH_SECTIONS_BLOCKS_MACRO,
	                 &DOC_READER_MACRO,
	                 &DOC_READER_BLOCKS_MACRO,
	                 &DOC_LINKS_MACRO,
	                 &DOC_IMAGES_MACRO,
	                 &DOC_CODE_BLOCKS_MACRO,
	                 &DOC_METADATA_MACRO,
	                 &DOC_STATS_MACRO}) {
		auto info = DefaultTableFunctionGenerator::CreateTableMacroInfo(*tm);
		loader.RegisterFunction(*info);
	}
	for (auto *tm : {&DOC_SECTIONS_ROWS_MACRO, &DOC_SECTIONS_TEXT_MACRO, &DOC_SECTIONS_MACRO}) {
		auto info = DefaultTableFunctionGenerator::CreateTableMacroInfo(*tm);
		loader.RegisterFunction(*info);
	}
	for (idx_t i = 0; SCALAR_MACROS[i].name != nullptr; i++) {
		// `definition` must outlive the call: on v2.0 the built DefaultMacro points
		// into it.
		std::string definition;
		auto macro = panduck::MakeDefaultMacro(SCALAR_MACROS[i], definition);
		auto info = DefaultFunctionGenerator::CreateInternalMacroInfo(macro);
		loader.RegisterFunction(*info);
	}

	TableFunction reg_tbl("panduck_register_table_reader",
	                      {LogicalType::VARCHAR, LogicalType::VARCHAR, list_of_varchar}, RegisterScan,
	                      RegisterBind<TABLE_KIND>, RegisterGlobalState::Init);
	panduck::AddNamedParameter(reg_tbl, "options", option_list);
	RegisterTableWithDesc(loader, reg_tbl, {"format", "function_name", "extensions"},
	                      "Register a custom table reader for a file format or extension.",
	                      {"SELECT * FROM panduck_register_table_reader('custom', "
	                       "'read_custom_tbl', ['.custom'])"});
}

} // namespace duckdb
