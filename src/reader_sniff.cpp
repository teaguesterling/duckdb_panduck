#include "reader_sniff.hpp"
#include "panduck_duckdb_compat.hpp"
#include "reader_registry.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"

#include <algorithm>
#include <cstring>

namespace duckdb {
namespace {

//! How much of `head` is examined, so a caller may pass a whole file.
const idx_t SNIFF_BYTES = 64 * 1024;

struct NameFormat {
	const char *name;
	const char *format;
};

//! "text" is the weak answer: see RegisterReaderSniffFunction's comment in the header.
//! A type absent here (application/octet-stream, application/zip, ...) says nothing.
const NameFormat BY_MIME[] = {
    {"text/plain", "text"},
    {"text/html", "html"},
    {"application/xhtml+xml", "html"},
    {"text/markdown", "markdown"},
    {"text/x-markdown", "markdown"},
    {"text/csv", "csv"},
    {"text/tab-separated-values", "tsv"},
    {"application/json", "json"},
    {"application/jsonl", "jsonl"},
    {"application/x-ndjson", "ndjson"},
    {"application/vnd.apache.parquet", "parquet"},
    {"application/x-parquet", "parquet"},
    {"application/pdf", "pdf"},
    {"application/epub+zip", "epub"},
    {"application/vnd.openxmlformats-officedocument.wordprocessingml.document", "docx"},
    {"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet", "xlsx"},
    {"application/vnd.oasis.opendocument.text", "odt"},
    {"application/rtf", "rtf"},
    {"text/rtf", "rtf"},
    {"application/x-ipynb+json", "ipynb"},
    {"application/toml", "toml"},
    {"application/yaml", "yaml"},
};

//! Suffixes no registry row claims: plain text, a second parquet spelling, and source
//! code, which dispatch sends to the code fallback without naming a language.
const NameFormat UNCLAIMED_SUFFIXES[] = {
    {".txt", "text"}, {".pq", "parquet"}, {".py", "py"}, {".sh", "sh"},
    {".bash", "sh"},  {".zsh", "sh"},     {".rb", "rb"}, {".js", "js"},
};

//! A shebang's interpreter, with any version number removed. Same names as the suffixes.
const NameFormat INTERPRETERS[] = {
    {"python", "py"}, {"sh", "sh"},   {"bash", "sh"}, {"zsh", "sh"},
    {"dash", "sh"},   {"ruby", "rb"}, {"node", "js"}, {"nodejs", "js"},
};

template <idx_t N>
std::string Find(const NameFormat (&table)[N], const std::string &name) {
	for (auto &row : table) {
		if (name == row.name) {
			return row.format;
		}
	}
	return std::string();
}

std::string FromMime(std::string mime) {
	mime = mime.substr(0, mime.find(';'));
	StringUtil::Trim(mime);
	return Find(BY_MIME, StringUtil::Lower(mime));
}

std::string FromName(ClientContext &context, const std::string &name) {
	auto ext = readers::ExtOfPath(context, name);
	// The name panduck gave the suffix at startup, which a registration cannot change
	// (a user's row takes its reader extension as its format: 'panduck' for .rtf).
	auto format = readers::ReaderRegistry::Get().BuiltinFormat(ext);
	if (format.empty()) {
		readers::ReaderEntry entry;
		if (!readers::ReaderRegistry::Get().Lookup(ext, entry)) {
			return Find(UNCLAIMED_SUFFIXES, ext);
		}
		format = entry.format;
	}
	// 'data' covers every tabular suffix; a caller needs to know which one. A user
	// registration without a companion extension has no format name at all.
	return format.empty() || format == "data" ? ext.substr(1) : format;
}

//! A zip is told apart by its local file headers, which precede each member's bytes. The
//! central directory is at the end of the file, so first bytes never include it.
std::string FromZip(const std::string &head) {
	static const char *const SIGNATURE = "PK\x03\x04";
	const idx_t HEADER = 30;
	auto u16 = [&](idx_t at) {
		return static_cast<idx_t>(static_cast<uint8_t>(head[at])) |
		       (static_cast<idx_t>(static_cast<uint8_t>(head[at + 1])) << 8);
	};
	for (auto pos = head.find(SIGNATURE); pos != std::string::npos; pos = head.find(SIGNATURE, pos + 4)) {
		if (pos + HEADER > head.size()) {
			break;
		}
		const idx_t name_length = u16(pos + 26);
		const idx_t extra_length = u16(pos + 28);
		if (pos + HEADER + name_length > head.size()) {
			break;
		}
		const auto name = head.substr(pos + HEADER, name_length);
		if (name == "mimetype") {
			// ODF and EPUB store this member uncompressed: its bytes are the type.
			const idx_t data = pos + HEADER + name_length + extra_length;
			auto is = [&](const char *type) {
				const idx_t length = std::strlen(type);
				// A '-' continues the type: ...opendocument.text-template is not odt.
				return data <= head.size() && head.compare(data, length, type) == 0 &&
				       (data + length == head.size() || head[data + length] != '-');
			};
			if (is("application/epub+zip")) {
				return "epub";
			}
			return is("application/vnd.oasis.opendocument.text") ? "odt" : "";
		}
		if (StringUtil::StartsWith(name, "word/")) {
			return "docx";
		}
		if (name == "META-INF/container.xml") {
			return "epub";
		}
	}
	return std::string();
}

std::string FromShebang(const std::string &head, idx_t start) {
	auto line = head.substr(start + 2, head.find_first_of("\r\n", start) - start - 2);
	std::replace(line.begin(), line.end(), '\t', ' ');
	bool after_env = false;
	for (auto &word : StringUtil::Split(line, ' ')) {
		if (word.empty() || (after_env && (word[0] == '-' || word.find('=') != std::string::npos))) {
			continue;
		}
		auto program = word.substr(word.find_last_of('/') + 1);
		if (!after_env && program == "env") {
			after_env = true;
			continue;
		}
		program.erase(program.find_last_not_of("0123456789.") + 1);
		return Find(INTERPRETERS, program);
	}
	return std::string();
}

std::string FromBytes(const char *bytes, idx_t size) {
	const std::string head(bytes, MinValue<idx_t>(size, SNIFF_BYTES));
	if (StringUtil::StartsWith(head, "%PDF")) {
		return "pdf";
	}
	if (StringUtil::StartsWith(head, "PAR1")) {
		return "parquet";
	}
	if (StringUtil::StartsWith(head, "PK\x03\x04")) {
		return FromZip(head);
	}
	const idx_t start = StringUtil::StartsWith(head, "\xEF\xBB\xBF") ? 3 : 0;
	if (head.compare(start, 5, "{\\rtf") == 0) {
		return "rtf";
	}
	if (head.compare(start, 2, "#!") == 0) {
		return FromShebang(head, start);
	}

	static const char *const SPACE = " \t\r\n";
	const auto first = head.find_first_not_of(SPACE, start);
	if (first == std::string::npos) {
		return std::string();
	}
	if (head[first] == '{' || head[first] == '[') {
		// The next character decides: a template tag, a markdown link and a TOML
		// section also open with these.
		const auto next = head.find_first_not_of(SPACE, first + 1);
		if (next == std::string::npos) {
			return std::string();
		}
		if (head[first] == '[') {
			return head[next] == '{' ? "json" : "";
		}
		if (head[next] != '"' && head[next] != '}') {
			return std::string();
		}
		return head.find("\"pandoc-api-version\"") != std::string::npos ? "pandoc" : "json";
	}
	if (head[first] == '<') {
		const auto lower = StringUtil::Lower(head.substr(first, 15));
		for (const std::string tag : {"<!doctype html", "<html"}) {
			// The tag must end there: <htmlish> is not html.
			if (StringUtil::StartsWith(lower, tag) &&
			    (lower.size() == tag.size() || std::strchr(" \t\r\n>/", lower[tag.size()]))) {
				return "html";
			}
		}
	}
	return std::string();
}

void SniffFormatFun(DataChunk &args, ExpressionState &state, Vector &result) {
	for (idx_t i = 0; i < args.size(); i++) {
		const auto name = args.data[0].GetValue(i);
		const auto mime = args.data[1].GetValue(i);
		const auto head = args.data[2].GetValue(i);

		const auto by_mime = mime.IsNull() ? std::string() : FromMime(StringValue::Get(mime));
		const bool weak = by_mime == "text";
		std::string format = weak ? std::string() : by_mime;
		if (format.empty() && !name.IsNull()) {
			format = FromName(panduck::ClientContextOf(state), StringValue::Get(name));
		}
		if (format.empty() && !head.IsNull()) {
			const auto &bytes = StringValue::Get(head);
			format = FromBytes(bytes.data(), bytes.size());
		}
		if (format.empty() && weak) {
			format = by_mime;
		}
		result.SetValue(i, format.empty() ? Value(LogicalType::VARCHAR) : Value(format));
	}
}

} // namespace

void RegisterReaderSniffFunction(ExtensionLoader &loader) {
	ScalarFunction sniff("panduck_sniff_format", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BLOB},
	                     LogicalType::VARCHAR, SniffFormatFun);
	// Each argument may be NULL, so the function must see NULL rows.
	panduck::SetNullHandling(sniff, FunctionNullHandling::SPECIAL_HANDLING);
	CreateScalarFunctionInfo info(std::move(sniff));
	info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
	FunctionDescription desc;
	desc.parameter_names = {"name", "mime", "head"};
	desc.description = "Return the format of a document from its file name or URL, MIME type and first bytes, "
	                   "or NULL when none of them says.";
	desc.examples = {"panduck_sniff_format('README.md', 'text/plain', NULL)"};
	desc.categories = {"panduck"};
	info.descriptions.push_back(desc);
	loader.RegisterFunction(std::move(info));
}

} // namespace duckdb
