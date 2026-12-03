#include "reader_families.hpp"
#include "reader_registry.hpp"
#include "panduck_duckdb_compat.hpp"

#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "utf8proc_wrapper.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"

#include <vector>

namespace duckdb {
namespace readers {

namespace {

//! The built-in rows. Extension self-registration of a family is not built: no
//! sibling registers with panduck today.
const FormatFamily FAMILIES[] = {
    {"ast", "sitting_duck", "ast_to_blocks", "language"},
    {"log", "duck_hunt", "read_duck_hunt_log", "format"},
    {"transcript", "quackie_stack", "read_session", "runtime"},
};

const FormatFamily *FindFamily(const std::string &name) {
	for (auto &f : FAMILIES) {
		if (name == f.family) {
			return &f;
		}
	}
	return nullptr;
}

std::string FamilyList() {
	vector<string> names;
	for (auto &f : FAMILIES) {
		names.push_back(f.family);
	}
	return StringUtil::Join(names, ", ");
}

//! duck_hunt peeks this many bytes to detect a format (its SNIFF_BUFFER_SIZE), so
//! panduck hands its detector the same head.
constexpr idx_t LOG_SNIFF_BYTES = 8192;

//! Ask the loaded extension, through a nested Connection on the same database.
//! A function that is absent from the catalog cannot appear in panduck's macro
//! SQL -- the whole CASE binds before any arm runs -- so detection lives here.
//! Never throws: every failure answers NULL, and the caller decides what that means.
//! When the query itself fails, `error_type` (if given) gets the type of its error.
bool AskDuckHunt(ClientContext &context, const std::string &sql, const Value &arg, Value &out,
                 ExceptionType *error_type = nullptr) {
	try {
		if (!ExtensionHelper::TryAutoLoadExtension(context, "duck_hunt")) {
			return false;
		}
		Connection con(DatabaseInstance::GetDatabase(context));
		auto stmt = con.Prepare(sql);
		if (stmt->HasError()) {
			if (error_type) {
				*error_type = stmt->GetErrorObject().Type();
			}
			return false;
		}
		vector<Value> args {arg};
		auto res = stmt->Execute(args);
		if (res->HasError()) {
			if (error_type) {
				*error_type = res->GetErrorType();
			}
			return false;
		}
		auto chunk = res->Fetch();
		if (!chunk || chunk->size() == 0) {
			return false;
		}
		out = chunk->GetValue(0, 0);
		return true;
	} catch (std::exception &) {
		return false;
	}
}

//! The first LOG_SNIFF_BYTES of a file, through DuckDB's FileSystem. False when the
//! path cannot be opened (a glob, a list, a missing file).
bool ReadHead(ClientContext &context, const std::string &path, std::string &out) {
	try {
		auto &fs = FileSystem::GetFileSystem(context);
		auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
		std::string buf(LOG_SNIFF_BYTES, '\0');
		auto n = handle->Read(&buf[0], LOG_SNIFF_BYTES);
		buf.resize(n < 0 ? 0 : idx_t(n));
		out = std::move(buf);
		return true;
	} catch (std::exception &) {
		return false;
	}
}

//! The longest line, in bytes, that the detector sees. duck_hunt_detect_format's time
//! grows faster than linearly in the length of one line (measured on duck_hunt v1.14.0:
//! 3,900 characters 1.7 s, 7,800 characters 7.0 s). A log line that duck_hunt matches
//! starts with its signal (a timestamp, a level, 'error[E...]', 'FAILED'), and 512 bytes
//! keeps a whole line of any of its formats' samples while bounding each line's cost.
//! A JSON report on one line is the exception: see PrepareLogHead.
constexpr idx_t LOG_SNIFF_LINE_BYTES = 512;

//! True when a line is one whole JSON value: its first and last non-blank bytes are
//! '{' and '}', or '[' and ']'.
bool IsJsonValueLine(const std::string &line) {
	auto first = line.find_first_not_of(" \t\r");
	auto last = line.find_last_not_of(" \t\r");
	if (first == std::string::npos) {
		return false;
	}
	return (line[first] == '{' && line[last] == '}') || (line[first] == '[' && line[last] == ']');
}

//! The texts the detector gets from a raw head, or false for a binary head. Only a NUL
//! byte makes a head binary: a build log with one Latin-1 byte is still a log.
//!
//! `cut` has each line cut to LOG_SNIFF_LINE_BYTES. `json` is the same, except that a
//! line that is one whole JSON value is kept whole; it is set only when the cut
//! shortened such a line. duck_hunt's JSON formats (eslint_json, ruff_json, ...) parse
//! the whole document to match it, so a JSON report written on one line matches only
//! when the detector sees all of it. In both texts, every invalid UTF-8 byte (a Latin-1
//! byte, or a sequence cut by the byte limits) becomes '?'.
bool PrepareLogHead(const std::string &raw, std::string &cut, std::string *json = nullptr) {
	if (raw.find('\0') != std::string::npos) {
		return false;
	}
	cut.clear();
	cut.reserve(raw.size());
	std::string whole;
	bool kept_json = false;
	idx_t start = 0;
	while (start < raw.size()) {
		auto end = raw.find('\n', start);
		auto len = (end == std::string::npos ? raw.size() : end) - start;
		auto line = raw.substr(start, len);
		auto shortened = line.substr(0, LOG_SNIFF_LINE_BYTES);
		bool keep = line.size() > LOG_SNIFF_LINE_BYTES && IsJsonValueLine(line);
		kept_json = kept_json || keep;
		cut += shortened;
		whole += keep ? line : shortened;
		if (end == std::string::npos) {
			break;
		}
		cut += '\n';
		whole += '\n';
		start = end + 1;
	}
	if (!cut.empty()) {
		Utf8Proc::MakeValid(&cut[0], cut.size());
	}
	if (json && kept_json) {
		Utf8Proc::MakeValid(&whole[0], whole.size());
		*json = std::move(whole);
	}
	return true;
}

//! The head of `path` as the detector first gets it. False when the file cannot be read or is binary.
bool ReadLogHead(ClientContext &context, const std::string &path, std::string &out) {
	std::string raw;
	return ReadHead(context, path, raw) && PrepareLogHead(raw, out);
}

//! The head the detector gets on its second look, or false when there is none: no line
//! that is one whole JSON value was cut, or the file cannot be read or is binary.
bool ReadLogJsonHead(ClientContext &context, const std::string &path, std::string &out) {
	std::string raw, cut;
	out.clear();
	return ReadHead(context, path, raw) && PrepareLogHead(raw, cut, &out) && !out.empty();
}

//! One detection per path per query. Dispatch SQL names the detector in several places
//! (the guess, the sub, the no-match check), and each ran it again: a format-less read of
//! one .log opened the file 38 times. The answer lives until the query ends, so a file
//! changed between two queries is read again.
struct LogDetectCache : public ClientContextState {
	struct Answer {
		bool ok;
		std::string format;
	};
	mutex lock;
	unordered_map<std::string, Answer> answers;
	void QueryEnd() override {
		lock_guard<mutex> l(lock);
		answers.clear();
	}
};

//! One question to duck_hunt's detector: the format name, or "" for no match.
bool AskDetector(ClientContext &context, const std::string &head, std::string &format) {
	Value v;
	if (!AskDuckHunt(context, "SELECT duck_hunt_detect_format($1::VARCHAR)", Value(head), v)) {
		return false;
	}
	// duck_hunt answers 'unknown' when no parser claims the content (measured, duck_hunt
	// v1.14.0); '' is treated the same, so either spelling means "no match" here.
	format = v.IsNull() ? std::string() : v.ToString();
	if (format == "unknown") {
		format.clear();
	}
	return true;
}

//! TWO LOOKS, CUT HEAD FIRST. The cut head bounds the detector's time and matches every
//! log whose lines start with their signal, JSON-lines logs included. Only when it
//! matches nothing, and the cut shortened a line that is one whole JSON value, does the
//! detector see that line whole. A JSON head of 8 KB can take seconds (measured on
//! duck_hunt v1.14.0: about 2 s for an array of objects, about 7.5 s for one string of
//! 8,000 characters), so a log the cut head matches never pays for it.
//!
//! THE SECOND LOOK IS FOR BARE 'log' ONLY (`json_look`). There the caller asked for
//! detection, and may wait for it. A read with no format only guesses, and a guess
//! stays cheap: it takes the first look alone.
bool DetectLogFormatUncached(ClientContext &context, const std::string &path, bool json_look,
                             std::string &format) {
	std::string raw, head, json;
	if (!ReadHead(context, path, raw) || !PrepareLogHead(raw, head, &json)) {
		return false;
	}
	if (!AskDetector(context, head, format)) {
		return false;
	}
	if (json_look && format.empty() && !json.empty()) {
		return AskDetector(context, json, format);
	}
	return true;
}

//! duck_hunt_detect_format over the file's head: the canonical format name, "" when
//! no parser claims it (duck_hunt says 'unknown'), or false when duck_hunt or the file is unavailable.
//! `json_look` allows the second look (see DetectLogFormatUncached); the answer is kept per path and per look.
bool DetectLogFormat(ClientContext &context, const std::string &path, bool json_look, std::string &format) {
	auto cache = context.registered_state->GetOrCreate<LogDetectCache>("panduck_log_detect");
	auto key = (json_look ? "json:" : "cut:") + path;
	{
		lock_guard<mutex> l(cache->lock);
		auto hit = cache->answers.find(key);
		if (hit != cache->answers.end()) {
			format = hit->second.format;
			return hit->second.ok;
		}
	}
	LogDetectCache::Answer answer;
	answer.ok = DetectLogFormatUncached(context, path, json_look, answer.format);
	lock_guard<mutex> l(cache->lock);
	cache->answers[key] = answer;
	format = answer.format;
	return answer.ok;
}

// ------------------------------------------------------------------ scalars

template <class OP>
void VarcharToVarchar(DataChunk &args, Vector &result, OP op) {
	UnifiedVectorFormat input;
	args.data[0].ToUnifiedFormat(input);
	auto data = UnifiedVectorFormat::GetData<string_t>(input);
	for (idx_t i = 0; i < args.size(); i++) {
		auto idx = input.sel->get_index(i);
		if (!input.validity.RowIsValid(idx)) {
			result.SetValue(i, Value());
			continue;
		}
		std::string out;
		if (op(data[idx].GetString(), out)) {
			result.SetValue(i, Value(out));
		} else {
			result.SetValue(i, Value());
		}
	}
}

void FormatFamilyFun(DataChunk &args, ExpressionState &, Vector &result) {
	VarcharToVarchar(args, result, [](const std::string &fmt, std::string &out) {
		out = FormatFamilyOf(fmt);
		return !out.empty();
	});
}

void FormatSubFun(DataChunk &args, ExpressionState &, Vector &result) {
	VarcharToVarchar(args, result, [](const std::string &fmt, std::string &out) {
		auto colon = fmt.find(':');
		if (colon == std::string::npos) {
			return false;
		}
		out = fmt.substr(colon + 1);
		return true;
	});
}

void FamilyExtensionFun(DataChunk &args, ExpressionState &, Vector &result) {
	VarcharToVarchar(args, result, [](const std::string &family, std::string &out) {
		auto f = FindFamily(StringUtil::Lower(family));
		if (!f) {
			return false;
		}
		out = f->reader_ext;
		return true;
	});
}

//! Whether a read of `path` as `format` is a LOG read: the log family named, or format
//! 'auto' on a .log file. Dispatch SQL evaluates every arm of its CASE, taken or not
//! (measured: the detector ran for an .odt read), so the log helpers must answer NULL
//! at once for every other read -- no file opened, no extension loaded.
bool IsLogRead(ClientContext &context, const std::string &path, const std::string &format) {
	try {
		if (format == "auto") {
			return ExtOfPath(context, path) == ".log";
		}
		return FormatFamilyOf(format) == "log";
	} catch (std::exception &) {
		return false;
	}
}

template <class OP>
void TwoVarchar(DataChunk &args, Vector &result, const LogicalType &type, OP op) {
	UnifiedVectorFormat a, b;
	args.data[0].ToUnifiedFormat(a);
	args.data[1].ToUnifiedFormat(b);
	auto ad = UnifiedVectorFormat::GetData<string_t>(a);
	auto bd = UnifiedVectorFormat::GetData<string_t>(b);
	for (idx_t i = 0; i < args.size(); i++) {
		auto ai = a.sel->get_index(i), bi = b.sel->get_index(i);
		if (!a.validity.RowIsValid(ai) || !b.validity.RowIsValid(bi)) {
			result.SetValue(i, Value(type));
			continue;
		}
		result.SetValue(i, op(ad[ai].GetString(), bd[bi].GetString()));
	}
}

void DetectLogFormatFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = panduck::ClientContextOf(state);
	TwoVarchar(args, result, LogicalType::VARCHAR, [&](const std::string &path, const std::string &format) {
		std::string out;
		// With no format ('auto') this is a guess: the first look only.
		if (!IsLogRead(context, path, format) || !DetectLogFormat(context, path, format != "auto", out)) {
			return Value(LogicalType::VARCHAR);
		}
		return Value(out);
	});
}

//! Does duck_hunt accept this format value? Asked of duck_hunt itself:
//! parse_duck_hunt_log binds the value through duck_hunt's own validation and
//! raises "Unknown format" for one it does not know -- which read_duck_hunt_log
//! does NOT do, because there an unknown 2nd argument is read as a path. So this
//! accepts exactly duck_hunt's set (formats, aliases, groups, comma lists) and
//! copies none of it.
//!
//! ONLY A BINDER ERROR MEANS "UNKNOWN". The name is checked when the query binds
//! ("Binder Error: Unknown format"). Some parsers then fail on the empty content
//! the check gives them (eslint_json, unity_test_xml and 8 more raise an Invalid
//! Input Error, measured on duck_hunt v1.14.0); duck_hunt knew those names.
void LogFormatKnownFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = panduck::ClientContextOf(state);
	TwoVarchar(args, result, LogicalType::BOOLEAN, [&](const std::string &path, const std::string &format) {
		if (!IsLogRead(context, path, format) || format.find(':') == std::string::npos) {
			return Value(LogicalType::BOOLEAN);
		}
		Value v;
		ExceptionType error_type = ExceptionType::INVALID;
		bool ok = AskDuckHunt(context, "SELECT count(*) FROM parse_duck_hunt_log('', $1::VARCHAR)",
		                      Value(format.substr(format.find(':') + 1)), v, &error_type);
		return Value::BOOLEAN(ok || (error_type != ExceptionType::INVALID && error_type != ExceptionType::BINDER));
	});
}

//! With no format, a strong guess for a file panduck has no reader for. Only a
//! `.log` that duck_hunt's own detection matches is guessed as 'log'.
//!
//! A `.jsonl` transcript guess is NOT built: quackie_stack exposes no detection
//! function, and panduck adds no harness signal check of its own.
//!
//! A guess never raises. A missing extension, an unreadable path or no match all
//! answer NULL, and dispatch takes today's path.
void GuessFamilyFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = panduck::ClientContextOf(state);
	VarcharToVarchar(args, result, [&](const std::string &path, std::string &out) {
		if (!IsLogRead(context, path, "auto")) {
			return false;
		}
		ReaderEntry claimed;
		if (ReaderRegistry::Get().Lookup(".log", claimed)) {
			return false; // a registered reader owns .log; the registry wins
		}
		std::string format;
		if (!DetectLogFormat(context, path, false, format) || format.empty()) {
			return false;
		}
		out = "log";
		return true;
	});
}

//! The text duck_hunt's detector gets for a file: its first 8 KB, each line cut to 512
//! bytes, invalid UTF-8 replaced. NULL for a binary (NUL-holding) or unreadable file.
void LogHeadFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = panduck::ClientContextOf(state);
	VarcharToVarchar(args, result,
	                 [&](const std::string &path, std::string &out) { return ReadLogHead(context, path, out); });
}

//! The text the detector gets on its second look: the head with each line that is one
//! whole JSON value kept whole. NULL when there is no second look.
void LogJsonHeadFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = panduck::ClientContextOf(state);
	VarcharToVarchar(args, result,
	                 [&](const std::string &path, std::string &out) { return ReadLogJsonHead(context, path, out); });
}

// ------------------------------------------------------------------ table fn

struct FamiliesState : public GlobalTableFunctionState {
	idx_t offset = 0;
	static unique_ptr<GlobalTableFunctionState> Init(ClientContext &, TableFunctionInitInput &) {
		return make_uniq<FamiliesState>();
	}
};

unique_ptr<FunctionData> FamiliesBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &return_types,
                                      panduck::BindNames &names) {
	names = {"family", "reader_ext", "function", "sub_param", "source"};
	return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::VARCHAR};
	return make_uniq<TableFunctionData>();
}

void FamiliesScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<FamiliesState>();
	const idx_t total = sizeof(FAMILIES) / sizeof(FAMILIES[0]);
	idx_t count = 0;
	while (state.offset < total && count < STANDARD_VECTOR_SIZE) {
		auto &f = FAMILIES[state.offset];
		output.data[0].SetValue(count, Value(f.family));
		output.data[1].SetValue(count, Value(f.reader_ext));
		output.data[2].SetValue(count, Value(f.function));
		output.data[3].SetValue(count, Value(f.sub_param));
		output.data[4].SetValue(count, Value(SOURCE_BUILTIN));
		state.offset++;
		count++;
	}
	output.SetCardinalityUnsafe(count);
}

void RegisterScalar(ExtensionLoader &loader, ScalarFunction fn, const vector<string> &params, const string &text,
                    const vector<string> &examples) {
	CreateScalarFunctionInfo info(std::move(fn));
	info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
	FunctionDescription desc;
	desc.parameter_names = params;
	desc.description = text;
	desc.examples = examples;
	desc.categories = {"panduck"};
	info.descriptions.push_back(desc);
	loader.RegisterFunction(std::move(info));
}

} // namespace

std::string FormatFamilyOf(const std::string &format) {
	auto colon = format.find(':');
	auto head = StringUtil::Lower(colon == std::string::npos ? format : format.substr(0, colon));
	if (FindFamily(head)) {
		return head;
	}
	if (colon == std::string::npos) {
		return std::string(); // a plain format name: not a family
	}
	throw InvalidInputException("panduck: unknown format family '%s' in '%s'; the families are %s", head, format,
	                            FamilyList());
}

std::string NormalizeFormatValue(const std::string &format) {
	auto family = FormatFamilyOf(format);
	auto colon = format.find(':');
	if (family.empty() || colon == std::string::npos) {
		return StringUtil::Lower(format);
	}
	return family + format.substr(colon);
}

} // namespace readers

void RegisterReaderFamilies(ExtensionLoader &loader) {
	using namespace readers;

	TableFunction families("panduck_reader_families", {}, FamiliesScan, FamiliesBind, FamiliesState::Init);
	CreateTableFunctionInfo info(std::move(families));
	info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
	FunctionDescription desc;
	desc.description = "Return the format families: format := '<family>:<sub>' reads through a sibling extension "
	                   "(ast: sitting_duck, log: duck_hunt, transcript: quackie_stack).";
	desc.examples = {"SELECT * FROM panduck_reader_families()"};
	desc.categories = {"panduck"};
	info.descriptions.push_back(desc);
	loader.RegisterFunction(std::move(info));

	ScalarFunction family("panduck_format_family", {LogicalType::VARCHAR}, LogicalType::VARCHAR, FormatFamilyFun);
	family.SetFallible();
	RegisterScalar(loader, family, {"format"},
	               "The family a format value names (ast, log, transcript), or NULL for a plain format. Raises for an "
	               "unknown family.",
	               {"panduck_format_family('log:cargo_build')"});

	RegisterScalar(loader,
	               ScalarFunction("panduck_format_sub", {LogicalType::VARCHAR}, LogicalType::VARCHAR, FormatSubFun),
	               {"format"}, "The text after the first ':' of a format value, or NULL when there is none.",
	               {"panduck_format_sub('log:regexp:^ERR')"});

	RegisterScalar(
	    loader,
	    ScalarFunction("panduck_family_extension", {LogicalType::VARCHAR}, LogicalType::VARCHAR, FamilyExtensionFun),
	    {"family"}, "The extension that reads a format family, or NULL.", {"panduck_family_extension('log')"});

	ScalarFunction detect("panduck_detect_log_format", {LogicalType::VARCHAR, LogicalType::VARCHAR},
	                      LogicalType::VARCHAR, DetectLogFormatFun);
	detect.SetFallible();
	RegisterScalar(loader, detect, {"path", "format"},
	               "duck_hunt's detected log format for a file's first 8 KB: '' when none matches, NULL when duck_hunt "
	               "or the file is unavailable, or when the read is not a log read. With format 'auto' (a guess) "
	               "the detector sees panduck_log_head only; otherwise also panduck_log_json_head when the first "
	               "look matches nothing.",
	               {"panduck_detect_log_format('build.log', 'log')"});

	ScalarFunction known("panduck_log_format_known", {LogicalType::VARCHAR, LogicalType::VARCHAR},
	                     LogicalType::BOOLEAN, LogFormatKnownFun);
	known.SetFallible();
	RegisterScalar(loader, known, {"path", "format"},
	               "Whether duck_hunt accepts the sub-format of a 'log:<sub>' value, asked of duck_hunt. NULL when the "
	               "value is not 'log:<sub>'.",
	               {"panduck_log_format_known('build.log', 'log:cargo_build')"});

	ScalarFunction head("panduck_log_head", {LogicalType::VARCHAR}, LogicalType::VARCHAR, LogHeadFun);
	head.SetFallible();
	RegisterScalar(loader, head, {"path"},
	               "The text panduck gives duck_hunt's format detector for a file: the first 8 KB, each line cut to "
	               "512 bytes, invalid UTF-8 bytes replaced by '?'. NULL for a binary file (one holding a NUL byte) "
	               "or one that cannot be read.",
	               {"panduck_log_head('build.log')"});

	ScalarFunction json_head("panduck_log_json_head", {LogicalType::VARCHAR}, LogicalType::VARCHAR, LogJsonHeadFun);
	json_head.SetFallible();
	RegisterScalar(loader, json_head, {"path"},
	               "The text duck_hunt's format detector gets on its second look, when panduck_log_head matched no "
	               "format: the same head, but a line that is one whole JSON value is not cut. NULL when no such line "
	               "was cut.",
	               {"panduck_log_json_head('report.log')"});

	ScalarFunction guess("panduck_guess_family", {LogicalType::VARCHAR}, LogicalType::VARCHAR, GuessFamilyFun);
	guess.SetFallible();
	RegisterScalar(loader, guess, {"path"},
	               "With no format: 'log' for a .log file that duck_hunt detects, else NULL. Never raises.",
	               {"panduck_guess_family('build.log')"});
}

} // namespace duckdb
