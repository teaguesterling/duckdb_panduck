#include "panduck/epub.hpp"

#include "panduck/block_json.hpp"
#include "panduck/container_status.hpp"
#include "panduck/slugify.hpp"
#include "panduck/vocabulary.hpp"
#include "panduck/zip_container.hpp"

// <cstdlib> (atoi), <string> (std::stoi), <cstdint> (int32_t) and <utility>
// (std::move, std::pair) are NAMED HERE even though src/epub_reader.cpp named
// none of them -- there they arrived through duckdb.hpp. <algorithm>
// (std::transform), <cctype> (isdigit/tolower), <functional> (std::function),
// <map> and <set> it did name. Declared rather than inherited, on textile's
// rule: what a file uses and what its includes promise should be the same set,
// and the next edit to block.hpp should not be able to break epub.
//
// NO panduck/doc_metadata.hpp, unlike docx and odt. epub's CollectMetadata
// reads Dublin Core out of the OPF package document directly rather than
// through a MetadataField table, and it has no body paragraphs to de-duplicate
// against -- so neither DOC_*_FIELDS nor DropDuplicatedMetadataParagraphs
// applies. Stated because its two siblings do use that header and the
// difference is easy to read as an omission.
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <pugixml.hpp>
#include <set>
#include <string>
#include <utility>
#include <vector>

// The parse core and the row flattening, moved out of src/epub_reader.cpp
// (issue #104, L2). Behaviour unchanged: the edits are the namespace
// (duckdb::epub -> panduck::epub), DuckBlockTypes:: -> DuckBlockVocabulary::
// (the same constants; DuckBlockTypes merely adds the LogicalType/Value helpers
// that cannot cross the seam), EpubRow -> panduck::Block, duckdb::ZipContainer
// -> the non-throwing ::panduck::ZipContainer, and FIVE throws turned into
// ContainerStatus reports -- the most of any reader, and the reason
// ContainerStatus has five codes rather than three.
//
// THE FLATTEN WAS NOT A FUNCTION, as in rtf, odt and docx. It lived INSIDE
// EpubBind, appending straight into `result->rows`, a DuckDB TableFunctionData
// member, along with `struct EpubRow`, a private copy of the duck_block row. The
// bind keeps the enablement check and the column schema and calls ReadEpub.

namespace panduck {
namespace epub {

namespace {

// ---------------------------------------------------------------------------
// paths
//
// Every href in an EPUB is relative to the file that names it: manifest hrefs
// to the OPF's directory, stylesheet links to the content document's. Getting
// this wrong reads the wrong member or none, so it is one shared helper rather
// than two ad-hoc ones.

std::string PercentDecode(const std::string &in) {
	std::string out;
	out.reserve(in.size());
	for (size_t i = 0; i < in.size(); i++) {
		if (in[i] == '%' && i + 2 < in.size() && isxdigit((unsigned char)in[i + 1]) &&
		    isxdigit((unsigned char)in[i + 2])) {
			out.push_back((char)std::stoi(in.substr(i + 1, 2), nullptr, 16));
			i += 2;
		} else {
			out.push_back(in[i]);
		}
	}
	return out;
}

std::string DirOf(const std::string &path) {
	auto slash = path.find_last_of('/');
	return slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
}

//! Join `href` onto `base_dir` and collapse . and .. segments. A fragment
//! (#anchor) is a position within a document, not part of its name, so it is
//! dropped.
std::string ResolvePath(const std::string &base_dir, const std::string &href) {
	std::string rel = PercentDecode(href.substr(0, href.find('#')));
	if (rel.empty()) {
		return std::string();
	}
	std::string joined = rel[0] == '/' ? rel.substr(1) : base_dir + rel;

	std::vector<std::string> parts;
	size_t start = 0;
	while (start <= joined.size()) {
		auto end = joined.find('/', start);
		auto segment = joined.substr(start, end == std::string::npos ? std::string::npos : end - start);
		if (segment == "..") {
			if (!parts.empty()) {
				parts.pop_back();
			}
		} else if (!segment.empty() && segment != ".") {
			parts.push_back(segment);
		}
		if (end == std::string::npos) {
			break;
		}
		start = end + 1;
	}
	std::string out;
	for (size_t i = 0; i < parts.size(); i++) {
		out += (i ? "/" : "") + parts[i];
	}
	return out;
}

// -----------------------------------------------------------------------------
// CSS
//
// WHERE THE LINE IS DRAWN, and it is the interesting decision in this reader.
//
// LibreOffice's EPUB export emits NO semantic markup whatsoever. There is no
// <h1>, no <ul>, no <strong>: every paragraph is <p class="paraN"> and every
// run is <span class="spanN">, with the meaning banished to a CSS file. pandoc
// reading such a file finds no headings and no emphasis at all -- it yields
// bare Spans.
//
// So a CSS declaration is read WHEN IT NAMES THE FORMATTING and not when the
// formatting would have to be INFERRED from it:
//
//     font-weight: bold          READ.   "bold" is the answer, not evidence for
//     it. font-size: 16pt            IGNORED. 16pt is evidence that this might
//     be a heading,
//                                and one paragraph's emphasis in a document
//                                with no headings looks exactly the same.
//
// That is the same distinction ODT's <office:automatic-styles> already forced
// -- a run names a style and the style carries fo:font-weight -- so this is the
// CSS spelling of machinery panduck already had, not a new liberty. It is also
// why LibreOffice EPUBs come out with formatting but without headings: the
// heading information is genuinely absent from the document, present only as a
// font size.

struct RunFormat {
	bool bold = false, italic = false, underline = false, strike = false, code = false;

	bool Plain() const {
		return !bold && !italic && !underline && !strike && !code;
	}
	//! duck_block's inline vocabulary is flat, so a run carrying several
	//! attributes is reported by its strongest. Same documented limitation as the
	//! other readers.
	std::string ElementType() const {
		if (code) {
			return DuckBlockVocabulary::INLINE_CODE;
		}
		if (bold) {
			return DuckBlockVocabulary::INLINE_BOLD;
		}
		if (italic) {
			return DuckBlockVocabulary::INLINE_ITALIC;
		}
		if (underline) {
			return DuckBlockVocabulary::INLINE_UNDERLINE;
		}
		if (strike) {
			return DuckBlockVocabulary::INLINE_STRIKETHROUGH;
		}
		return DuckBlockVocabulary::INLINE_TEXT;
	}
};

std::string Trim(const std::string &s) {
	auto b = s.find_first_not_of(" \t\r\n");
	if (b == std::string::npos) {
		return std::string();
	}
	auto e = s.find_last_not_of(" \t\r\n");
	return s.substr(b, e - b + 1);
}

std::string Lower(std::string s) {
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)tolower(c); });
	return s;
}

//! Apply a `prop: value; prop: value` declaration list to `fmt`. Shared by CSS
//! rule bodies and by the style="" attribute, which is the same grammar.
void ApplyDeclarations(const std::string &decls, RunFormat &fmt) {
	size_t start = 0;
	while (start < decls.size()) {
		auto end = decls.find(';', start);
		auto decl = decls.substr(start, end == std::string::npos ? std::string::npos : end - start);
		auto colon = decl.find(':');
		if (colon != std::string::npos) {
			auto prop = Lower(Trim(decl.substr(0, colon)));
			auto value = Lower(Trim(decl.substr(colon + 1)));
			if (prop == "font-weight") {
				// Numeric weights are CSS's other spelling of the same fact; 600 is
				// where the spec puts the boundary between normal and bold.
				fmt.bold = value == "bold" || value == "bolder" ||
				           (!value.empty() && isdigit((unsigned char)value[0]) && atoi(value.c_str()) >= 600);
			} else if (prop == "font-style") {
				fmt.italic = value == "italic" || value == "oblique";
			} else if (prop == "text-decoration" || prop == "text-decoration-line") {
				fmt.strike = value.find("line-through") != std::string::npos;
				fmt.underline = value.find("underline") != std::string::npos;
			}
		}
		if (end == std::string::npos) {
			break;
		}
		start = end + 1;
	}
}

//! class name -> formatting, gathered from every stylesheet a content document
//! links.
using CssRules = std::map<std::string, RunFormat>;

//! A deliberately small CSS reader: rule bodies keyed by a single class
//! selector, which is all any writer uses to express run formatting. Anything
//! more selective (descendant combinators, @media, specificity) would need a
//! cascade to be correct, and being half-right about a cascade is worse than
//! ignoring the rule.
void ParseCss(const std::string &css, CssRules &rules) {
	// Comments can contain braces, so they go before any brace matching.
	std::string src;
	src.reserve(css.size());
	for (size_t i = 0; i < css.size();) {
		if (css[i] == '/' && i + 1 < css.size() && css[i + 1] == '*') {
			auto close = css.find("*/", i + 2);
			i = close == std::string::npos ? css.size() : close + 2;
		} else {
			src.push_back(css[i++]);
		}
	}

	size_t pos = 0;
	while (pos < src.size()) {
		auto open = src.find('{', pos);
		if (open == std::string::npos) {
			break;
		}
		auto close = src.find('}', open);
		if (close == std::string::npos) {
			break;
		}
		std::string selectors = src.substr(pos, open - pos);
		std::string body = src.substr(open + 1, close - open - 1);
		pos = close + 1;
		if (!selectors.empty() && selectors.find('@') != std::string::npos) {
			continue; // at-rules nest their own blocks; not read
		}

		size_t sel_start = 0;
		while (sel_start < selectors.size()) {
			auto comma = selectors.find(',', sel_start);
			auto sel =
			    Trim(selectors.substr(sel_start, comma == std::string::npos ? std::string::npos : comma - sel_start));
			// `.name` or `tag.name` only -- one class, no combinators.
			auto dot = sel.find('.');
			bool simple = dot != std::string::npos && sel.find_first_of(" >+~:[") == std::string::npos &&
			              sel.find('.', dot + 1) == std::string::npos && dot + 1 < sel.size();
			if (simple) {
				auto name = sel.substr(dot + 1);
				RunFormat fmt = rules.count(name) ? rules[name] : RunFormat();
				ApplyDeclarations(body, fmt);
				rules[name] = fmt;
			}
			if (comma == std::string::npos) {
				break;
			}
			sel_start = comma + 1;
		}
	}
}

// --------------------------------------------------------------------------
// XHTML

//! Tags whose text belongs to the block itself, not to a nested block.
const std::set<std::string> BLOCK_LEAF = {"p",  "h1", "h2", "h3",  "h4",         "h5",     "h6",
                                          "li", "dt", "dd", "pre", "figcaption", "caption"};

//! Tags that contribute structure and are walked through without emitting a
//! block of their own. ul/ol/dl are here because pandoc's own model has no
//! list-wrapper block -- its BulletList is the wrapper, and the items are what
//! survive canonicalisation.
const std::set<std::string> TRANSPARENT = {"body", "figure", "hgroup", "ul", "ol"};

//! HTML5's sectioning set, which is EXACTLY duck_block's `role` vocabulary --
//! the spec adopted it deliberately rather than by coincidence. Each becomes a
//! `section` naming its own role, following heading+heading_level rather than
//! minting a type per variant.
//!
//! These were transparent, emitting no block at all, which is worse than the
//! <section>-as -div bug they sat beside: a wrong-but-visible element can be
//! corrected downstream or caught by a lint, while an element that emits
//! nothing is indistinguishable from a document that never had one. Mislabelled
//! information is recoverable; absent is not.
const std::set<std::string> SECTIONING = {"section", "article", "aside", "nav", "header", "footer", "main"};

//! Not read. `table` is skipped in every panduck reader alike -- modelling
//! tables needs table/row/cell blocks, and doing it in one reader only would
//! make the vocabulary mean different things per format.
// NOTE WHAT IS *NOT* HERE. `table` was, alongside script and style, which meant
// every cell's TEXT was discarded rather than its structure. duck_block still
// has no structural table. When this was written duck_block had no table_row or
// table_cell and `table` itself carried an opaque Pandoc tuple, so panduck
// could not represent the grid either way -- but skipping was shipping a BUG
// (the words are gone) to avoid a GAP (the shape is unrepresented) that it had
// regardless. Falling through to the transparent branch yielded the cells as
// paragraphs: honestly wrong about shape, honestly right about content.
//
// That is history now. Spec 5.0 gave `table` the native {headers, rows} schema
// and the table branch in WalkBlocks emits it, so <table> is neither skipped
// nor transparent. Kept as a record of why it must never go back into this set:
// whatever is unrepresentable about a construct, discarding its text is the one
// response that is always wrong.
const std::set<std::string> SKIPPED = {"head", "script", "style", "template", "svg", "math"};

bool IsBlockTag(const std::string &tag) {
	return BLOCK_LEAF.count(tag) || TRANSPARENT.count(tag) || SECTIONING.count(tag) || SKIPPED.count(tag) ||
	       tag == "div" || tag == "blockquote" || tag == "hr";
}

struct Run {
	RunFormat fmt;
	std::string text;
	std::string href, src;
	//! An image whose alt attribute was written, even as alt="" (#107).
	bool text_present = false;
};

//! Resolve the formatting a start tag contributes: the element's own semantics,
//! then its class, then its style attribute -- least to most specific, which is
//! the order CSS itself resolves them in.
RunFormat FormatFor(const pugi::xml_node &node, const std::string &tag, const RunFormat &inherited,
                    const CssRules &rules) {
	RunFormat fmt = inherited;
	if (tag == "strong" || tag == "b") {
		fmt.bold = true;
	} else if (tag == "em" || tag == "i" || tag == "cite" || tag == "var") {
		fmt.italic = true;
	} else if (tag == "u" || tag == "ins") {
		fmt.underline = true;
	} else if (tag == "del" || tag == "s" || tag == "strike") {
		fmt.strike = true;
	} else if (tag == "code" || tag == "kbd" || tag == "samp" || tag == "tt") {
		fmt.code = true;
	}

	// class="a b" applies each rule in turn.
	std::string classes = node.attribute("class").value();
	size_t start = 0;
	while (start < classes.size()) {
		auto end = classes.find_first_of(" \t", start);
		auto name = classes.substr(start, end == std::string::npos ? std::string::npos : end - start);
		auto it = rules.find(name);
		if (it != rules.end()) {
			// A class rule states the formatting outright, so it REPLACES rather than
			// ORs: LibreOffice's .span1 {} means plain, and OR-ing would make every
			// run after a bold one bold.
			RunFormat from_class = it->second;
			fmt.bold = from_class.bold || fmt.bold;
			fmt.italic = from_class.italic || fmt.italic;
			fmt.underline = from_class.underline || fmt.underline;
			fmt.strike = from_class.strike || fmt.strike;
		}
		if (end == std::string::npos) {
			break;
		}
		start = end + 1;
	}

	std::string style = node.attribute("style").value();
	if (!style.empty()) {
		ApplyDeclarations(style, fmt);
	}
	return fmt;
}

void AppendRun(std::vector<Run> &runs, const RunFormat &fmt, const std::string &text, const std::string &href,
               const std::string &src) {
	if (!runs.empty() && href.empty() && src.empty() && runs.back().href.empty() && runs.back().src.empty() &&
	    runs.back().fmt.ElementType() == fmt.ElementType()) {
		runs.back().text += text;
		return;
	}
	// Members are set by name: the default initializer on text_present makes Run a
	// non-aggregate under C++11, which libpanduck builds with, so Run {...} is refused.
	Run run;
	run.fmt = fmt;
	run.text = text;
	run.href = href;
	run.src = src;
	runs.push_back(std::move(run));
}

//! The `src` of an <img>, resolved against the content document unless it is a URL or a data URI.
std::string ImageSrc(const pugi::xml_node &img, const std::string &base_dir) {
	std::string src = img.attribute("src").value();
	if (src.find("://") == std::string::npos && src.compare(0, 5, "data:") != 0) {
		src = ResolvePath(base_dir, src);
	}
	return src;
}

//! THE MOST LEVELS OF NESTED ELEMENTS A WALK THAT BUILDS ROWS GOES DOWN. The walks below
//! recurse, once per level, and a chapter that nests 50 000 elements overflowed the stack and
//! ended the process. Past this depth the reader stops and reports it (the chapter and this
//! number), because quietly dropping the rest would lose text.
//!
//! WHY 128. Measured on a 256 KB stack: WalkBlocks takes up to about 1.3 KB a level and
//! CollectRuns about 0.3 KB. A walk can go MAX_NESTING levels in WalkBlocks and, from a leaf,
//! as many in CollectRuns, so the worst case is about 128 * 1.6 KB = 210 KB. That fits the
//! smallest stack of a platform we build for, 1 MB on Windows, with a factor of 4, and a
//! 512 KB thread stack with a factor of 2. Real books nest tens of levels: Word and Calibre
//! exports reach 10 to 20. A walk that only collects text (AppendDescendantText) is a loop and
//! has no limit.
const int MAX_NESTING = 128;

void CollectRuns(const pugi::xml_node &node, const RunFormat &inherited, const std::string &href, const CssRules &rules,
                 const std::string &base_dir, std::vector<Run> &runs, int nest, bool &too_deep) {
	if (nest > MAX_NESTING) {
		too_deep = true;
		return;
	}
	for (auto child : node.children()) {
		if (child.type() == pugi::node_pcdata || child.type() == pugi::node_cdata) {
			std::string text = child.value();
			if (!text.empty()) {
				AppendRun(runs, inherited, text, href, std::string());
			}
			continue;
		}
		if (child.type() != pugi::node_element) {
			continue;
		}
		std::string tag = Lower(child.name());
		if (SKIPPED.count(tag)) {
			continue;
		}
		if (tag == "br") {
			AppendRun(runs, inherited, " ", href, std::string());
			continue;
		}
		if (tag == "img") {
			// Alt text is the image's text content. src is resolved against the
			// content document so it names a MEMBER OF THE ARCHIVE -- a consumer
			// extracting the image needs that, and "../images/cover.png" is
			// meaningless without knowing which chapter said it. href below is
			// deliberately NOT resolved: a link may point outside the book and
			// carries a #fragment that resolution would drop, so it is reported
			// exactly as authored.
			Run img;
			img.fmt = inherited;
			img.text = child.attribute("alt").value();
			img.src = ImageSrc(child, base_dir);
			img.text_present = static_cast<bool>(child.attribute("alt"));
			runs.push_back(std::move(img));
			continue;
		}
		std::string child_href = href;
		if (tag == "a" && child.attribute("href")) {
			child_href = child.attribute("href").value();
		}
		CollectRuns(child, FormatFor(child, tag, inherited, rules), child_href, rules, base_dir, runs, nest + 1,
		            too_deep);
	}
}

//! True when this element carries nested blocks, which decides whether its own
//! text is read here or by the recursion. <li>text</li> and
//! <li><p>text</p></li> are both legal and mean the same thing.
bool HasBlockChildren(const pugi::xml_node &node) {
	for (auto child : node.children()) {
		if (child.type() == pugi::node_element && IsBlockTag(Lower(child.name()))) {
			return true;
		}
	}
	return false;
}

struct DocContext {
	CssRules rules;
	std::string base_dir;
	//! Set by a walk that reached MAX_NESTING. Mutable: the walks take the context by const reference.
	mutable bool too_deep = false;
};

//! A cell's text, through the same run collection every other block uses -- so
//! entities, nested formatting and whitespace behave identically to a
//! paragraph's. The native table projection is TEXT ONLY by design: it is the
//! renderable form, and a cell's inline tree has nowhere to live in
//! `{"headers": [...], "rows": [[...]]}`.
std::string CellText(const pugi::xml_node &cell, const DocContext &ctx) {
	std::vector<Run> runs;
	CollectRuns(cell, RunFormat(), std::string(), ctx.rules, ctx.base_dir, runs, 0, ctx.too_deep);
	std::string all;
	for (auto &r : runs) {
		all += r.text;
	}
	return Trim(all);
}

//! True when every cell in the row is a <th>. Used only when the table has no
//! <thead>: a leading all-<th> row is the header row, and a row with a mix is
//! not.
bool IsHeaderRow(const pugi::xml_node &row) {
	bool any = false;
	for (auto cell : row.children()) {
		if (cell.type() != pugi::node_element) {
			continue;
		}
		std::string tag = cell.name();
		if (tag != "th" && tag != "td") {
			continue;
		}
		any = true;
		if (tag != "th") {
			return false;
		}
	}
	return any;
}

//! Collect every <tr> under a table, at any depth -- thead/tbody/tfoot are
//! optional in HTML and real EPUBs use all the spellings.
void CollectRows(const pugi::xml_node &node, std::vector<pugi::xml_node> &rows, int nest, bool &too_deep) {
	if (nest > MAX_NESTING) {
		too_deep = true;
		return;
	}
	for (auto child : node.children()) {
		if (child.type() != pugi::node_element) {
			continue;
		}
		std::string tag = child.name();
		if (tag == "tr") {
			rows.push_back(child);
		} else if (tag == "thead" || tag == "tbody" || tag == "tfoot") {
			CollectRows(child, rows, nest + 1, too_deep);
		}
	}
}

//! THE CLASS THE DOCUMENT GAVE THIS ELEMENT (#182): its XHTML `class` tokens, then its
//! EPUB 3 `epub:type` tokens, joined by one space with duplicates dropped. Both are
//! already class-shaped, so they are kept verbatim rather than slugged.
std::string SourceClasses(const pugi::xml_node &node) {
	std::string out;
	std::set<std::string> seen;
	for (const char *attr : {"class", "epub:type"}) {
		std::string value = node.attribute(attr).value();
		size_t start = 0;
		while (start < value.size()) {
			auto begin = value.find_first_not_of(" \t\n\r", start);
			if (begin == std::string::npos) {
				break;
			}
			auto end = value.find_first_of(" \t\n\r", begin);
			std::string token = value.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
			if (seen.insert(token).second) {
				if (!out.empty()) {
					out += ' ';
				}
				out += token;
			}
			start = end == std::string::npos ? value.size() : end;
		}
	}
	return out;
}

void EmitBlock(const pugi::xml_node &node, const std::string &element_type, int heading_level, const DocContext &ctx,
               std::vector<EpubBlock> &out, int depth, const std::string &role = std::string()) {
	std::vector<Run> runs;
	CollectRuns(node, RunFormat(), std::string(), ctx.rules, ctx.base_dir, runs, 0, ctx.too_deep);

	std::string all;
	bool any_format = false;
	for (auto &r : runs) {
		all += r.text;
		if (!r.fmt.Plain() || !r.href.empty() || !r.src.empty()) {
			any_format = true;
		}
	}
	if (Trim(all).empty() && !any_format) {
		return; // whitespace-only
	}

	EpubBlock block;
	block.element_type = element_type;
	block.heading_level = heading_level;
	block.level = depth;
	block.role = role;
	block.css_class = SourceClasses(node);
	if (heading_level > 0) {
		block.id = node.attribute("id").value();
	}
	// Headings always flatten -- see the RTF, DOCX and ODT readers for why.
	if (!any_format || heading_level > 0) {
		block.content = Trim(all);
	} else {
		for (auto &r : runs) {
			EpubInline inl;
			inl.content = r.text;
			inl.content_present = r.text_present;
			inl.href = r.href;
			inl.src = r.src;
			inl.element_type = !r.src.empty()    ? DuckBlockVocabulary::INLINE_IMAGE
			                   : !r.href.empty() ? DuckBlockVocabulary::INLINE_LINK
			                                     : r.fmt.ElementType();
			block.inlines.push_back(std::move(inl));
		}
	}
	out.push_back(std::move(block));
}

//! The language a class attribute names, as written, or "". `language-xxx` is HTML5's form.
//! `sourceCode xxx` is pandoc's: the first token that is not one of pandoc's own markers.
//! A class with neither (`highlight`, `sourceCode` alone) names no language.
std::string LanguageFromClass(const std::string &classes) {
	std::vector<std::string> tokens;
	size_t start = 0;
	while (start < classes.size()) {
		auto begin = classes.find_first_not_of(" \t\n\r", start);
		if (begin == std::string::npos) {
			break;
		}
		auto end = classes.find_first_of(" \t\n\r", begin);
		tokens.push_back(classes.substr(begin, end == std::string::npos ? std::string::npos : end - begin));
		start = end == std::string::npos ? classes.size() : end;
	}
	bool pandoc = false;
	for (auto &t : tokens) {
		if (t.compare(0, 9, "language-") == 0 && t.size() > 9) {
			return t.substr(9);
		}
		pandoc = pandoc || t == "sourceCode";
	}
	if (pandoc) {
		for (auto &t : tokens) {
			if (t != "sourceCode" && t != "numberSource" && t != "numberLines" && t != "lineAnchors") {
				return t;
			}
		}
	}
	return std::string();
}

//! The text of an element and of everything under it, in document order. A <br> is a line
//! break. pandoc writes a highlighted listing as <pre><code><span>..</span></code></pre>,
//! so the text of a code block sits in descendants, not in the <pre>'s first text node.
void AppendDescendantText(const pugi::xml_node &root, std::string &out) {
	// A loop with no recursion, so any nesting depth is read in full.
	auto node = root.first_child();
	while (node) {
		if (node.type() == pugi::node_pcdata || node.type() == pugi::node_cdata) {
			out += node.value();
		} else if (node.type() == pugi::node_element) {
			if (Lower(node.name()) == "br") {
				out += '\n';
			} else if (node.first_child()) {
				node = node.first_child();
				continue;
			}
		}
		// next node in document order: a sibling, else the nearest ancestor's sibling
		while (node && !node.next_sibling()) {
			node = node.parent();
			if (node == root) {
				return;
			}
		}
		node = node.next_sibling();
	}
}

void WalkBlocks(const pugi::xml_node &node, const DocContext &ctx, std::vector<EpubBlock> &out, int depth, int nest) {
	if (nest > MAX_NESTING) {
		ctx.too_deep = true;
		return;
	}
	for (auto child : node.children()) {
		if (ctx.too_deep) {
			return;
		}
		if (child.type() == pugi::node_pcdata || child.type() == pugi::node_cdata) {
			// Bare text directly inside a container is rare but legal, and dropping
			// it would be the ODT text:list mistake again: losing structure is a gap,
			// losing text is a bug.
			//
			// It becomes a `plain` -- a block-level run with NO paragraph semantics
			// -- because that is exactly what it is: the author wrote a naked run and
			// no <p>. This is what discriminates a TIGHT list item from a loose one,
			// and the discrimination is a property of the RUN rather than of its
			// container: an item can hold block children and still be tight, which
			// pandoc confirms by emitting Plain rather than Para for `- outer` with
			// an indented sublist. A reader that decided tightness from "does the
			// item have block children" collapses the two spellings into one and
			// loses the distinction silently.
			std::string text = Trim(child.value());
			if (!text.empty()) {
				EpubBlock block;
				block.element_type = DuckBlockVocabulary::TYPE_PLAIN;
				block.level = depth;
				block.content = text;
				out.push_back(std::move(block));
			}
			continue;
		}
		if (child.type() != pugi::node_element) {
			continue;
		}
		std::string tag = Lower(child.name());
		if (SKIPPED.count(tag)) {
			continue;
		}

		if (tag.size() == 2 && tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6') {
			EmitBlock(child, DuckBlockVocabulary::TYPE_HEADING, tag[1] - '0', ctx, out, depth);
		} else if (tag == "hr") {
			EpubBlock block;
			block.element_type = DuckBlockVocabulary::TYPE_HR;
			block.level = depth;
			block.container = true;
			out.push_back(std::move(block));
		} else if (tag == "pre") {
			EpubBlock block;
			block.element_type = DuckBlockVocabulary::TYPE_CODE;
			block.level = depth;
			block.css_class = SourceClasses(child);
			// A <pre> means its whitespace is the content, so it is taken raw rather
			// than through the run collector, which folds runs of spaces.
			std::string text;
			bool nested = false;
			for (auto grand : child.children()) {
				nested = nested || grand.type() == pugi::node_element;
			}
			if (nested) {
				AppendDescendantText(child, text);
			} else {
				text = child.text().get();
				if (text.empty()) {
					text = Trim(child.child_value());
				}
			}
			block.content = text;
			block.content_present = true;
			// The <code> child's class is the cleaner one: pandoc puts numberSource and
			// numberLines on the <pre>.
			block.language = LanguageFromClass(child.child("code").attribute("class").value());
			if (block.language.empty()) {
				block.language = LanguageFromClass(child.attribute("class").value());
			}
			out.push_back(std::move(block));
		} else if (tag == "img") {
			// An <img> that is not inside a text block, as in <figure><img><figcaption>.
			// Inside a paragraph it is an inline row, from CollectRuns. Same shape as that
			// row: alt text as content, the archive member as src.
			EpubBlock block;
			block.element_type = DuckBlockVocabulary::TYPE_IMAGE;
			block.level = depth;
			block.content = child.attribute("alt").value();
			block.content_present = static_cast<bool>(child.attribute("alt"));
			block.src = ImageSrc(child, ctx.base_dir);
			out.push_back(std::move(block));
		} else if (tag == "ul" || tag == "ol" || tag == "dl") {
			// A LIST IS A CONTAINER. Previously these fell through to the
			// unknown-element branch, which recursed and dropped the grouping: the
			// <li>s came out as bare list_items with nothing saying they belonged
			// together, or whether they were bulleted or numbered.
			//
			// <dl> IS HERE NOW, and the route it took matters. It was briefly emitted
			// as list_type='bullet' -- a straight falsehood about the document --
			// then moved to the transparent path deliberately, because duck_block had
			// no settled shape for definition lists and guessing a parent type is how
			// a format grows a shape nobody can consume.
			//
			// Spec 5.0 settled it: a definition list IS a list kind. `deflist` is
			// deprecated and duck_blocks_lint warns on it. So the deferral is
			// DISCHARGED rather than abandoned -- the condition it was waiting on
			// ("until there is a real answer to conform to") was met upstream, and
			// this comment is the only thing that would have said so.
			EpubBlock block;
			block.element_type = DuckBlockVocabulary::TYPE_LIST;
			block.container = true;
			block.level = depth;
			block.css_class = SourceClasses(child);
			block.list_type = (tag == "ol")   ? DuckBlockVocabulary::LIST_TYPE_ORDERED
			                  : (tag == "dl") ? DuckBlockVocabulary::LIST_TYPE_DEFINITION
			                                  : DuckBlockVocabulary::LIST_TYPE_BULLET;
			if (tag == "ol") {
				std::string start = child.attribute("start").value();
				block.list_start = start.empty() ? "1" : start;
				block.number_style = "Decimal";
				block.number_delim = "Period";
			}
			out.push_back(std::move(block));
			WalkBlocks(child, ctx, out, depth + 1, nest + 1);
		} else if (tag == "blockquote" || tag == "div" || SECTIONING.count(tag)) {
			bool structural = tag != "blockquote";
			EpubBlock block;
			// <section> IS SEMANTIC AND <div> IS NOT, and duck_block distinguishes
			// them: HTML's own spec calls div "an element of last resort", while
			// `section` says the author marked structure. Mapping <section> onto div
			// asserts the document had no semantic sectioning when it did -- a
			// placeholder standing in for a real type, which is the same defect as
			// <dl> wearing the <ul> branch. Which kind of section lives in
			// attributes['role'], following the heading+heading_level convention
			// rather than minting a type per variant.
			block.element_type = tag == "blockquote"     ? DuckBlockVocabulary::TYPE_BLOCKQUOTE
			                     : SECTIONING.count(tag) ? DuckBlockVocabulary::TYPE_SECTION
			                                             : DuckBlockVocabulary::TYPE_DIV;
			if (SECTIONING.count(tag)) {
				block.role = tag;
			}
			block.css_class = SourceClasses(child);
			block.container = true;
			block.level = depth;
			auto before = out.size();
			out.push_back(std::move(block));
			WalkBlocks(child, ctx, out, depth + 1, nest + 1);
			if (structural && out.size() == before + 1) {
				// A div or section that turned out to contain nothing is layout
				// scaffolding, not structure -- pandoc's own EPUB writer emits an empty
				// <section class="titlepage"> in every book. An empty blockquote is
				// kept, because writing one is an authorial act rather than a wrapper.
				out.pop_back();
			}
		} else if (!std::string(child.attribute("epub:type").value()).empty() &&
		           std::string(child.attribute("epub:type").value()).find("pagebreak") != std::string::npos) {
			// EPUB 3 PRINT-EQUIVALENT PAGINATION. `<span epub:type="pagebreak"
			// title="42"/>` is how a reflowable book records where the PRINT
			// edition's page 42 began, and it is what citation and library workflows
			// depend on -- "page 42 of the print edition" is unanswerable without it.
			//
			// The allowlist previously said no panduck source exposes page boundaries
			// because "epub paginates by spine document". Half right, and the wrong
			// half was doing the work: spine items are DOCUMENT boundaries --
			// chapters -- and correctly are not pages. This construct is a page and
			// was being discarded, because the reader never read epub:type at all. No
			// fixture contained one, which is why nothing noticed.
			//
			// The number comes from `title`, which is where EPUB 3 puts the label;
			// `id` is an anchor target and often carries a prefix like "pg42", so it
			// is a fallback rather than a peer.
			std::string label = child.attribute("title").value();
			if (label.empty()) {
				label = child.attribute("id").value();
			}
			EpubBlock block;
			block.element_type = DuckBlockVocabulary::TYPE_PAGE;
			block.level = depth;
			block.page_number = label;
			out.push_back(std::move(block));
		} else if (tag == "table") {
			// SPEC 5.0: `table` carries the NATIVE schema {"headers": [...], "rows":
			// [[...]]} in `content`, encoding='json'. It is the only element_type
			// whose content is JSON.
			//
			// This too was a HELD deferral, and its comment stated the condition: the
			// cells came through as bare `plain` runs -- "honestly wrong about shape,
			// honestly right about content" -- with "when a structural table lands
			// upstream this becomes a real mapping". It landed. Before that it was
			// worse still: <table> sat in the SKIPPED set beside <script>, discarding
			// every cell's text, which contradicted this reader's own rule that
			// losing structure is a gap and losing text is a bug.
			//
			// THE PROJECTION IS LOSSY AND panduck HAS NOWHERE TO PUT WHAT IT DROPS.
			// colspan, rowspan, alignment and multiple bodies are flattened away.
			// duck_block's answer is attributes['pandoc_ast'], which preserves the
			// verbatim Pandoc tuple -- but panduck never HAS a tuple. It reads XHTML,
			// not Pandoc JSON, so there is nothing authentic to preserve and
			// synthesising one would put a fabricated artifact in the slot reserved
			// for the faithful one. So the attribute is omitted and the loss is real.
			// Documented rather than hidden.
			std::vector<pugi::xml_node> rows;
			CollectRows(child, rows, 0, ctx.too_deep);

			std::vector<std::string> headers;
			size_t first_body = 0;
			auto thead = child.child("thead");
			if (thead) {
				std::vector<pugi::xml_node> head_rows;
				CollectRows(thead, head_rows, 0, ctx.too_deep);
				if (!head_rows.empty()) {
					for (auto cell : head_rows[0].children()) {
						std::string ct = cell.name();
						if (ct == "th" || ct == "td") {
							headers.push_back(CellText(cell, ctx));
						}
					}
					first_body = head_rows.size();
				}
			} else if (!rows.empty() && IsHeaderRow(rows[0])) {
				// No <thead>, but a leading all-<th> row means the same thing.
				for (auto cell : rows[0].children()) {
					std::string ct = cell.name();
					if (ct == "th" || ct == "td") {
						headers.push_back(CellText(cell, ctx));
					}
				}
				first_body = 1;
			}

			std::vector<std::vector<std::string>> body;
			for (size_t r = first_body; r < rows.size(); r++) {
				std::vector<std::string> cells;
				for (auto cell : rows[r].children()) {
					std::string ct = cell.name();
					if (ct == "th" || ct == "td") {
						cells.push_back(CellText(cell, ctx));
					}
				}
				if (cells.empty()) {
					continue; // a <tr> with no cells contributes no row rather than an
					          // empty one
				}
				body.push_back(std::move(cells));
			}
			bool any_row = !body.empty();
			std::string json = BuildTableJson(headers, body);

			if (!headers.empty() || any_row) {
				// An empty table emits nothing, matching the empty-div rule above: a
				// table with no cells is scaffolding, and a row of
				// `{"headers":[],"rows":[]}` says a table was there while carrying
				// nothing a consumer can use.
				EpubBlock block;
				block.element_type = DuckBlockVocabulary::TYPE_TABLE;
				block.content = std::move(json);
				block.encoding = DuckBlockVocabulary::ENCODING_JSON;
				block.level = depth;
				out.push_back(std::move(block));

				// <caption> is a real block and has no home in the projection, so it
				// stays a child of the table rather than being swallowed with the
				// cells.
				auto caption = child.child("caption");
				if (caption) {
					EmitBlock(caption, DuckBlockVocabulary::TYPE_CAPTION, 0, ctx, out, depth + 1);
				}
			}
		} else if (BLOCK_LEAF.count(tag)) {
			auto type = (tag == "li" || tag == "dt" || tag == "dd") ? DuckBlockVocabulary::TYPE_LIST_ITEM
			            : tag == "figcaption" || tag == "caption"   ? DuckBlockVocabulary::TYPE_CAPTION
			                                                        : DuckBlockVocabulary::TYPE_PARAGRAPH;
			// spec 5.0: role distinguishes the two halves of a definition list, the
			// same discriminator `section` uses for its seven sectioning kinds.
			std::string item_role = (tag == "dt")   ? DuckBlockVocabulary::ROLE_TERM
			                        : (tag == "dd") ? DuckBlockVocabulary::ROLE_DEFINITION
			                                        : std::string();
			if (HasBlockChildren(child)) {
				// <li><p>..</p></li>: the LOOSE form. The item is a container and its
				// text is read by the blocks inside it -- a real `paragraph`, because
				// the source wrote one.
				EpubBlock block;
				block.element_type = type;
				block.container = true;
				block.level = depth;
				block.role = item_role;
				block.css_class = SourceClasses(child);
				out.push_back(std::move(block));
				WalkBlocks(child, ctx, out, depth + 1, nest + 1);
			} else {
				// <li>text</li>: the TIGHT form, and its run belongs on the ITEM.
				//
				// duck_block 6.0: `content` is populated IF AND ONLY IF the container's
				// only child is a plain text run, and `plain` is for a run with NOWHERE
				// ELSE to live -- beside a block sibling, or at the document root. A
				// lone run inside a list item has somewhere, so it is content and no
				// child is emitted at all. EmitBlock already implements exactly that
				// rule.
				//
				// This briefly emitted `list_item(NULL) > plain(text)` instead. The
				// tight/loose distinction it was reaching for is real -- the two forms
				// render with different spacing, and HTML, Pandoc and duck_block all
				// carry it -- but 6.0 carries it through the CONTENT RULE rather than
				// the type: tight puts the text on the item, loose grows a paragraph.
				// Emitting `plain` there said "this run had nowhere to go" about a run
				// that did.
				EmitBlock(child, type, 0, ctx, out, depth, item_role);
			}
		} else {
			// Unknown or transparent element: recurse. Never drop, for the same
			// reason as the bare-text case above.
			WalkBlocks(child, ctx, out, depth, nest + 1);
		}
	}
}

// ---------------------------------------------------------------------------
// lenient chapter parsing
//
// A content document is meant to be XHTML, and a strict XML parse is right for
// the container and the OPF: without them there is no book. A CHAPTER is
// different. EPUBs in the wild carry HTML that is not well-formed XML -- `<br>`
// with no slash, `&nbsp;`, a bare `&` -- because e-book readers parse leniently
// and nobody notices. MEASURED in the duckeyefs spike: pandoc 3.9 wrote the Rust
// book as an EPUB with 22 of 26 chapters failing pugixml, and the whole book was
// refused for it. So a chapter that fails gets two more tries, and the book is
// read either way:
//
//   1. RepairXhtml fixes the HTML-isms an XML parser rejects and nothing else:
//      named entities XML does not define, a bare `&`, and void elements written
//      without a closing slash. The repaired text is the same document.
//   2. If that still fails (an unclosed <p>, say), ChapterAsText keeps the
//      chapter's text as paragraphs, split where block-level tags were.
//      Structure is lost for that chapter only; its words are not.

//! HTML named entities that XML does not predefine, as code points. The common
//! ones in book text; an entity not listed here is written out as text
//! (`&amp;name;`) so the parse goes through and the reader can still see it.
const std::map<std::string, uint32_t> &HtmlEntities() {
	static const std::map<std::string, uint32_t> table = {
	    {"nbsp", 0xA0},     {"iexcl", 0xA1},    {"cent", 0xA2},     {"pound", 0xA3},    {"yen", 0xA5},
	    {"sect", 0xA7},     {"uml", 0xA8},      {"copy", 0xA9},     {"ordf", 0xAA},     {"laquo", 0xAB},
	    {"not", 0xAC},      {"shy", 0xAD},      {"reg", 0xAE},      {"macr", 0xAF},     {"deg", 0xB0},
	    {"plusmn", 0xB1},   {"sup2", 0xB2},     {"sup3", 0xB3},     {"acute", 0xB4},    {"micro", 0xB5},
	    {"para", 0xB6},     {"middot", 0xB7},   {"sup1", 0xB9},     {"ordm", 0xBA},     {"raquo", 0xBB},
	    {"frac14", 0xBC},   {"frac12", 0xBD},   {"frac34", 0xBE},   {"iquest", 0xBF},   {"times", 0xD7},
	    {"divide", 0xF7},   {"Agrave", 0xC0},   {"Aacute", 0xC1},   {"Auml", 0xC4},     {"Ccedil", 0xC7},
	    {"Eacute", 0xC9},   {"Ntilde", 0xD1},   {"Ouml", 0xD6},     {"Uuml", 0xDC},     {"szlig", 0xDF},
	    {"agrave", 0xE0},   {"aacute", 0xE1},   {"acirc", 0xE2},    {"auml", 0xE4},     {"aring", 0xE5},
	    {"ccedil", 0xE7},   {"egrave", 0xE8},   {"eacute", 0xE9},   {"ecirc", 0xEA},    {"euml", 0xEB},
	    {"iacute", 0xED},   {"iuml", 0xEF},     {"ntilde", 0xF1},   {"oacute", 0xF3},   {"ouml", 0xF6},
	    {"uacute", 0xFA},   {"uuml", 0xFC},     {"ndash", 0x2013},  {"mdash", 0x2014},  {"lsquo", 0x2018},
	    {"rsquo", 0x2019},  {"sbquo", 0x201A},  {"ldquo", 0x201C},  {"rdquo", 0x201D},  {"bdquo", 0x201E},
	    {"dagger", 0x2020}, {"Dagger", 0x2021}, {"bull", 0x2022},   {"hellip", 0x2026}, {"permil", 0x2030},
	    {"prime", 0x2032},  {"Prime", 0x2033},  {"lsaquo", 0x2039}, {"rsaquo", 0x203A}, {"euro", 0x20AC},
	    {"trade", 0x2122},  {"larr", 0x2190},   {"uarr", 0x2191},   {"rarr", 0x2192},   {"darr", 0x2193},
	    {"harr", 0x2194},   {"rArr", 0x21D2},   {"lArr", 0x21D0},   {"hArr", 0x21D4},   {"minus", 0x2212},
	    {"le", 0x2264},     {"ge", 0x2265},     {"ne", 0x2260},     {"infin", 0x221E},  {"thinsp", 0x2009},
	    {"ensp", 0x2002},   {"emsp", 0x2003},   {"zwnj", 0x200C},   {"zwj", 0x200D},    {"lrm", 0x200E},
	    {"rlm", 0x200F},    {"alpha", 0x3B1},   {"beta", 0x3B2},    {"gamma", 0x3B3},   {"delta", 0x3B4},
	    {"lambda", 0x3BB},  {"mu", 0x3BC},      {"pi", 0x3C0},      {"sigma", 0x3C3},   {"check", 0x2713}};
	return table;
}

bool IsVoidTag(const std::string &tag) {
	static const std::set<std::string> voids = {"area",  "base", "br",   "col",   "embed",  "hr",    "img",
	                                            "input", "link", "meta", "param", "source", "track", "wbr"};
	return voids.count(tag) > 0;
}

bool IsNameChar(char c) {
	return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == ':' || c == '.';
}

//! One bit per quote state of a tag scan: none, `'`, `"`.
unsigned char QuoteBit(char quote) {
	return quote == 0 ? 1 : (quote == '\'' ? 2 : 4);
}

//! Fix what an XML parser rejects in HTML-flavoured XHTML, and nothing else:
//! entities, bare ampersands and void elements. Comments, CDATA and processing
//! instructions are copied untouched, since `&` and `<br>` mean nothing there.
std::string RepairXhtml(const std::string &in) {
	std::string out;
	out.reserve(in.size() + in.size() / 16);
	std::vector<unsigned char> dead; // see the tag scan below; empty until a scan fails
	size_t i = 0;
	while (i < in.size()) {
		char c = in[i];
		if (c == '<') {
			// Copied verbatim: <!-- -->, <![CDATA[ ]]>, <? ?>, <!DOCTYPE>.
			const char *close = NULL;
			if (in.compare(i, 4, "<!--") == 0) {
				close = "-->";
			} else if (in.compare(i, 9, "<![CDATA[") == 0) {
				close = "]]>";
			} else if (in.compare(i, 2, "<?") == 0) {
				close = "?>";
			} else if (in.compare(i, 2, "<!") == 0) {
				close = ">";
			}
			if (close) {
				size_t end = in.find(close, i);
				end = end == std::string::npos ? in.size() : end + std::string(close).size();
				out.append(in, i, end - i);
				i = end;
				continue;
			}
			// `<` followed by no name (a space, a digit, `<>`) is text ("a < b"). Decided from
			// the characters after it, before any scan for a `>`: a name has no `>` or quote
			// in it, so the tag's end cannot change the answer.
			size_t name_at = i + (i + 1 < in.size() && in[i + 1] == '/' ? 2 : 1);
			if (name_at >= in.size() || !IsNameChar(in[name_at])) {
				out += "&lt;";
				i++;
				continue;
			}
			// A tag. Find its end, skipping quoted attribute values. A scan that reaches
			// the end of the input without a `>` marks every (offset, quote state) it
			// passed in `dead`; a later scan that reaches one stops there, since the
			// first scan already showed the end is all that is left. Without this, every
			// stray `<` rescans the rest of the chapter: quadratic.
			size_t j = i + 1;
			char quote = 0;
			bool found = false;
			while (j < in.size()) {
				if (!dead.empty() && (dead[j] & QuoteBit(quote))) {
					break;
				}
				char d = in[j];
				if (quote) {
					if (d == quote) {
						quote = 0;
					}
				} else if (d == '"' || d == '\'') {
					quote = d;
				} else if (d == '>') {
					found = true;
					break;
				}
				j++;
			}
			if (!found) {
				// No closing '>': a stray '<' in text.
				if (dead.empty()) {
					dead.assign(in.size() + 1, 0);
				}
				char q = 0;
				for (size_t k = i + 1; k < j; k++) {
					dead[k] |= QuoteBit(q);
					if (q) {
						q = in[k] == q ? 0 : q;
					} else if (in[k] == '"' || in[k] == '\'') {
						q = in[k];
					}
				}
				out += "&lt;";
				i++;
				continue;
			}
			std::string tag_text = in.substr(i, j - i + 1);
			bool closing = tag_text.size() > 1 && tag_text[1] == '/';
			size_t n = closing ? 2 : 1;
			size_t name_end = n;
			while (name_end < tag_text.size() && IsNameChar(tag_text[name_end])) {
				name_end++;
			}
			std::string name = Lower(tag_text.substr(n, name_end - n));
			if (IsVoidTag(name)) {
				if (closing) {
					// </br> and friends: the element was already closed.
					i = j + 1;
					continue;
				}
				size_t k = tag_text.size() - 2; // the char before '>'
				while (k > 0 && std::isspace(static_cast<unsigned char>(tag_text[k]))) {
					k--;
				}
				if (tag_text[k] != '/') {
					tag_text.insert(tag_text.size() - 1, "/");
				}
			}
			out += tag_text;
			i = j + 1;
			continue;
		}
		if (c == '&') {
			size_t j = i + 1;
			while (j < in.size() && j - i <= 32 && (std::isalnum(static_cast<unsigned char>(in[j])) || in[j] == '#')) {
				j++;
			}
			std::string name = in.substr(i + 1, j - i - 1);
			bool terminated = j < in.size() && in[j] == ';';
			if (terminated && !name.empty()) {
				if (name[0] == '#' || name == "amp" || name == "lt" || name == "gt" || name == "quot" ||
				    name == "apos") {
					out.append(in, i, j - i + 1);
					i = j + 1;
					continue;
				}
				auto it = HtmlEntities().find(name);
				if (it != HtmlEntities().end()) {
					out += "&#" + std::to_string(it->second) + ";";
					i = j + 1;
					continue;
				}
			}
			out += "&amp;";
			i++;
			continue;
		}
		out += c;
		i++;
	}
	return out;
}

bool IsBreakingTag(const std::string &tag) {
	static const std::set<std::string> tags = {
	    "p",       "div",   "br",     "hr",     "li",  "ul",         "ol",         "h1",    "h2",
	    "h3",      "h4",    "h5",     "h6",     "pre", "blockquote", "tr",         "table", "section",
	    "article", "aside", "header", "footer", "nav", "figure",     "figcaption", "dd",    "dt"};
	return tags.count(tag) > 0;
}

//! The last resort for a chapter no repair makes well-formed: its text, as a
//! minimal XHTML body of paragraphs, cut where a block-level tag stood. Scripts,
//! styles and the head are dropped; entities are decoded by the parse, after
//! RepairXhtml-style escaping of what is left.
void ChapterAsText(const std::string &in, pugi::xml_document &doc) {
	std::vector<std::string> paras;
	std::string cur;
	auto flush = [&]() {
		// Collapse whitespace the way a browser does.
		std::string norm;
		bool space = false;
		for (char ch : cur) {
			if (std::isspace(static_cast<unsigned char>(ch))) {
				space = !norm.empty();
			} else {
				if (space) {
					norm += ' ';
					space = false;
				}
				norm += ch;
			}
		}
		if (!norm.empty()) {
			paras.push_back(norm);
		}
		cur.clear();
	};
	size_t i = 0;
	std::string skip_until; // inside <script>, <style> or <head>
	while (i < in.size()) {
		if (in[i] == '<') {
			size_t j = in.find('>', i);
			if (j == std::string::npos) {
				cur += in.substr(i);
				break;
			}
			std::string tag_text = in.substr(i + 1, j - i - 1);
			bool closing = !tag_text.empty() && tag_text[0] == '/';
			size_t n = closing ? 1 : 0;
			size_t e = n;
			while (e < tag_text.size() && IsNameChar(tag_text[e])) {
				e++;
			}
			std::string name = Lower(tag_text.substr(n, e - n));
			if (!skip_until.empty()) {
				if (closing && name == skip_until) {
					skip_until.clear();
				}
			} else if (!closing && (name == "script" || name == "style" || name == "head")) {
				if (tag_text.empty() || tag_text[tag_text.size() - 1] != '/') {
					skip_until = name;
				}
			} else if (IsBreakingTag(name)) {
				flush();
			}
			i = j + 1;
			continue;
		}
		if (skip_until.empty()) {
			cur += in[i];
		}
		i++;
	}
	flush();
	auto body = doc.append_child("html").append_child("body");
	for (auto &text : paras) {
		auto p = body.append_child("p");
		// The text still holds entity references; RepairXhtml leaves the defined
		// ones and escapes the rest, and a one-node parse decodes them.
		pugi::xml_document frag;
		std::string wrapped = "<t>" + RepairXhtml(text) + "</t>";
		if (frag.load_buffer(wrapped.data(), wrapped.size(), pugi::parse_default | pugi::parse_ws_pcdata)) {
			p.append_child(pugi::node_pcdata).set_value(frag.child("t").text().get());
		} else {
			p.append_child(pugi::node_pcdata).set_value(text.c_str());
		}
	}
}

//! Parse one archive member as XML. REPORTS failure through `status` and
//! returns false; the caller returns an empty result and src/epub_reader.cpp
//! raises the InvalidInputException this used to throw itself.
//!
//! `doc` is an OUT-PARAMETER rather than the return value, which is the one
//! structural change here: the throwing version returned the document by value,
//! and once there is a bool to return as well, moving pugi::xml_document out of
//! a function is both a C++11 question (it is move-only) and pointless when the
//! caller can own it. `path` is gone from the signature too -- it was only ever
//! there to build the message, and the message is the tail's now.
bool ParseXml(const std::string &xml, const std::string &member, pugi::xml_document &doc, ContainerStatus &status) {
	// parse_ws_pcdata for the same reason DOCX and ODT need it: a whitespace-only
	// text node between two spans is real inter-word spacing, and the default
	// flags discard it.
	auto parsed = doc.load_buffer(xml.data(), xml.size(), pugi::parse_default | pugi::parse_ws_pcdata);
	if (!parsed) {
		status = ContainerStatus::MalformedXml(member, parsed.description());
		return false;
	}
	return true;
}

} // namespace

//! The OPF's Dublin Core, as duck_block `value` elements.
//!
//! Every EPUB carried this and panduck dropped all of it -- a DISCARD, not a
//! fidelity gap, and the only unrecoverable one this reader had. The OPF was
//! already parsed for the manifest and spine; the metadata sat in the same
//! tree, unread.
//!
//! KEYS ARE PANDOC'S, NOT DUBLIN CORE'S. dc:creator -> author, dc:title ->
//! title. Measured against pandoc 3.1.3 rather than assumed: preserving the
//! `dc:` prefixes is the obvious reading and nothing in the vocabulary would
//! have objected to it, so a consumer would have got `dc:title` from an EPUB
//! and `title` from everything else.
//!
//! SHAPE IS MetaInlines, which is what pandoc emits for every one of these --
//! so `value`/`inlines` with the text as an inline CHILD, not `value`/`string`
//! with the text in content. A title read from a panduck EPUB and one read
//! through pandoc_ast_to_blocks have to be the same shape or the vocabulary
//! buys nothing.
//!
//! ORDER IS ALPHABETICAL BY KEY. Pandoc's Meta is a map and serialises sorted,
//! so this matches what the converter produces for the same document. OPF
//! document order would be more faithful to the file and less comparable to the
//! reference; the reference wins, because disagreeing with it is the expensive
//! kind of difference.
void CollectMetadata(const pugi::xml_node &package, std::vector<EpubBlock> &out) {
	// Only the fields pandoc actually extracts. dcterms:modified and the rest of
	// the OPF's <meta> soup are deliberately absent: emitting fields pandoc does
	// not would put panduck ahead of the reference in a direction nobody has
	// asked for, and the gap is recorded rather than silently filled.
	static const std::pair<const char *, const char *> DC_TO_PANDOC[] = {
	    {"dc:creator", "author"},    {"dc:date", "date"},   {"dc:identifier", "identifier"},
	    {"dc:language", "language"}, {"dc:title", "title"},
	};
	auto meta = package.child("metadata");
	if (!meta) {
		return;
	}
	std::map<std::string, std::string> found; // sorted by pandoc key, which is the emission order
	for (auto &pair : DC_TO_PANDOC) {
		auto node = meta.child(pair.first);
		if (!node) {
			continue;
		}
		// AN EMPTY FIELD IS STILL A FIELD. <dc:title/> is emitted, with no inline
		// child.
		//
		// I had this the other way -- skipping empties on the reasoning that a
		// blank value asserts nothing. duck_block_utils measured pandoc and ruled
		// against it: pandoc emits the KEY with an empty value in every format that
		// has one. Present-and-empty is not absent, and a consumer cannot recover
		// "the document declared a title and left it blank" from silence. Dropping
		// it discards a fact the reference preserved.
		found[pair.second] = Trim(node.child_value());
	}
	for (auto &kv : found) {
		EpubBlock block;
		block.kind = DuckBlockVocabulary::KIND_VALUE;
		block.element_type = DuckBlockVocabulary::VALUE_INLINES;
		block.key = kv.first;
		block.level = 1;
		if (!kv.second.empty()) {
			// No child for an empty field: `value`/`inlines` with no inline children
			// IS the empty spelling, matching pandoc's MetaInlines []. A child
			// carrying "" would be a run of no text, which is a different and
			// meaningless claim.
			EpubInline text;
			text.element_type = DuckBlockVocabulary::INLINE_TEXT;
			text.content = kv.second;
			block.inlines.push_back(std::move(text));
		}
		out.push_back(std::move(block));
	}
}

std::vector<EpubBlock> ParseEpubFile(ByteSource &source, ContainerStatus &status) {
	status = ContainerStatus();
	// THE NON-THROWING ZipContainer. The src/ wrapper this used to name
	// (duckdb::ZipContainer, constructed with the reader name so it could build a
	// message) raises IOException on a bad open and InvalidInputException from
	// ReadRequired. Behind the seam neither type exists, so the open is TESTED and
	// the required member read through a plain Read. The reader name is gone from
	// this side entirely: it is the name of a DuckDB table function.
	//
	// THE CONTAINER STAYS OPEN FOR THE WHOLE FUNCTION, which is what makes the
	// source's lifetime load-bearing here rather than incidental: every spine
	// member below is read through `source` long after this line.
	::panduck::ZipContainer zip(source);
	if (!zip.IsOpen()) {
		status = ContainerStatus::NotAZip();
		return std::vector<EpubBlock>();
	}

	// META-INF/container.xml is the ONLY path an EPUB fixes. Everything else is
	// found by following it, which is why a missing one means "a ZIP, but not an
	// EPUB".
	std::string container_xml;
	if (!zip.Read("META-INF/container.xml", container_xml)) {
		status = ContainerStatus::MissingMember("META-INF/container.xml");
		return std::vector<EpubBlock>();
	}
	pugi::xml_document container;
	if (!ParseXml(container_xml, "META-INF/container.xml", container, status)) {
		return std::vector<EpubBlock>();
	}
	std::string opf_path =
	    container.child("container").child("rootfiles").child("rootfile").attribute("full-path").value();
	if (opf_path.empty()) {
		status = ContainerStatus::ManifestNoRoot();
		return std::vector<EpubBlock>();
	}
	opf_path = ResolvePath(std::string(), opf_path);

	std::string opf_xml;
	if (!zip.Read(opf_path.c_str(), opf_xml)) {
		status = ContainerStatus::ManifestRootMissing(opf_path);
		return std::vector<EpubBlock>();
	}
	pugi::xml_document opf;
	if (!ParseXml(opf_xml, opf_path, opf, status)) {
		return std::vector<EpubBlock>();
	}
	auto opf_dir = DirOf(opf_path);

	auto package = opf.child("package");
	std::map<std::string, std::string> manifest; // id -> archive member
	std::map<std::string, std::string> media;    // id -> media type
	for (auto item : package.child("manifest").children("item")) {
		std::string id = item.attribute("id").value();
		if (id.empty()) {
			continue;
		}
		manifest[id] = ResolvePath(opf_dir, item.attribute("href").value());
		media[id] = item.attribute("media-type").value();
	}

	// THE SPINE IS THE READING ORDER. ZIP member order is arbitrary and the
	// manifest is a set, so this is the only statement of what order a human
	// reads the book in.
	std::vector<std::string> documents;
	for (auto itemref : package.child("spine").children("itemref")) {
		std::string idref = itemref.attribute("idref").value();
		auto it = manifest.find(idref);
		if (it == manifest.end() || it->second.empty()) {
			continue;
		}
		auto type = media[idref];
		if (type.empty() || type.find("xhtml") != std::string::npos || type.find("html") != std::string::npos) {
			documents.push_back(it->second);
		}
	}

	std::map<std::string, CssRules> stylesheets; // member -> rules, shared across chapters
	std::vector<EpubBlock> blocks;
	for (auto &doc_path : documents) {
		std::string doc_xml;
		std::string cause;
		auto read = zip.ReadMember(doc_path.c_str(), doc_xml, &cause);
		if (read == ::panduck::ZipContainer::READ_MISSING) {
			continue; // a spine entry naming a missing member is the book's bug, not
			          // ours
		}
		if (read == ::panduck::ZipContainer::READ_FAILED) {
			// A member that IS listed but will not extract is a damaged file, and
			// skipping it hands the reader a book with a chapter silently gone
			// (duckeye#74). Say so, with the part and the cause.
			status = ContainerStatus::PartUnreadable(doc_path, cause);
			return std::vector<EpubBlock>();
		}
		pugi::xml_document content;
		// A CHAPTER that is not well-formed is repaired, or read as text, rather
		// than failing the book (see "lenient chapter parsing" above). Its status
		// is local: only the container and the OPF can fail a whole book.
		ContainerStatus chapter_status;
		if (!ParseXml(doc_xml, doc_path, content, chapter_status)) {
			content.reset();
			if (!ParseXml(RepairXhtml(doc_xml), doc_path, content, chapter_status)) {
				content.reset();
				ChapterAsText(doc_xml, content);
			}
		}
		auto html = content.child("html");

		DocContext ctx;
		ctx.base_dir = DirOf(doc_path);
		for (auto link : html.child("head").children("link")) {
			std::string rel = Lower(link.attribute("rel").value());
			if (rel.find("stylesheet") == std::string::npos) {
				continue;
			}
			auto css_path = ResolvePath(ctx.base_dir, link.attribute("href").value());
			auto cached = stylesheets.find(css_path);
			if (cached == stylesheets.end()) {
				CssRules rules;
				std::string css;
				if (zip.Read(css_path.c_str(), css)) {
					ParseCss(css, rules);
				}
				cached = stylesheets.emplace(css_path, std::move(rules)).first;
			}
			for (auto &rule : cached->second) {
				ctx.rules[rule.first] = rule.second;
			}
		}
		// An inline <style> in the head is resolved the same way as a linked sheet.
		for (auto style : html.child("head").children("style")) {
			ParseCss(style.child_value(), ctx.rules);
		}

		WalkBlocks(html.child("body"), ctx, blocks, 1, 0);
		if (ctx.too_deep) {
			status = ContainerStatus::NestingTooDeep(doc_path, MAX_NESTING);
			return std::vector<EpubBlock>();
		}
	}
	// AFTER the blocks, which spec 6.2 makes a contract rather than a
	// convenience.
	CollectMetadata(package, blocks);
	return blocks;
}

//! The path form, which is now a DELEGATE and nothing else (issue #120 step 2).
//!
//! THE `FileSource` IS A LOCAL, and that is the lifetime rule rather than a
//! shortcut: `ZipContainer` holds its source by reference and reads members on
//! demand -- dozens of times for a book -- so the source must outlive every
//! read. It does: the whole parse happens inside the call below, and the file is
//! closed when this function returns. `FileSource` never throws on a missing
//! path; its `Size()` is then 0, `mz_zip_reader_init` refuses an archive that
//! small, and the overload reports `NotAZip`, which is byte-for-byte the
//! behaviour this function had when it called `ZipContainer(path)` itself.
std::vector<EpubBlock> ParseEpubFile(const std::string &path, ContainerStatus &status) {
	FileSource source(path);
	return ParseEpubFile(source, status);
}

//! Flatten format-shaped blocks into duck_block rows.
//!
//! LIFTED OUT OF EpubBind, where it was fused into the DuckDB bind rather than
//! sitting after the parse core as a `BuildRows` free function. It names no
//! DuckDB type -- only vocabulary constants -- and moving it is what lets a
//! non-DuckDB consumer get rows at all.
std::vector<Block> ReadEpub(ByteSource &source, ContainerStatus &status) {
	std::vector<Block> rows;
	int32_t order = 0;
	for (auto &block : ParseEpubFile(source, status)) {
		Block row;
		row.kind = block.kind.empty() ? DuckBlockVocabulary::KIND_BLOCK : block.kind;
		row.element_type = block.element_type;
		// '' where the source wrote an empty value, NULL only where it wrote none (#107).
		row.content = block.content.empty() && !block.content_present ? NullableString::Null() : block.content;
		// ENCODING SET EXPLICITLY, not defaulted, and DERIVED FROM EPUB'S OWN BIND.
		// EpubRow declared `std::string encoding = DuckBlockTypes::ENCODING_TEXT;`
		// -- with a comment saying so, because column 4 emitted that as a hardcoded
		// constant until spec 5.0 gave `table` a JSON content schema -- and the
		// loop's whole contribution was
		// `if (!block.encoding.empty()) { row.encoding = block.encoding; }`.
		// panduck::Block defaults encoding to the EMPTY STRING, so transcribing
		// that `if` alone would have blanked the encoding on every epub row: no
		// compile error, and the SQL suite asserts encoding in only a few places.
		// The ternary is the two spellings made equivalent. Tenth reader in a row.
		row.encoding = block.encoding.empty() ? DuckBlockVocabulary::ENCODING_TEXT : block.encoding;
		row.element_order = order++;
		if (block.heading_level > 0) {
			row.attributes[DuckBlockVocabulary::ATTR_HEADING_LEVEL] = std::to_string(block.heading_level);
			// THE ANCHOR (#182): the author's own id on the <hN> when there is one, else
			// pandoc's slug of the title. pandoc 3.1.3 gives these headings none; panduck
			// gives one by Teague's ruling of 2026-11-13.
			if (!block.id.empty()) {
				row.attributes["id"] = block.id;
			} else if (!block.content.empty()) {
				row.attributes["id"] = HeadingSlug(block.content, '-');
			}
		}
		if (!block.role.empty()) {
			row.attributes[DuckBlockVocabulary::ATTR_ROLE] = block.role;
		}
		if (!block.css_class.empty()) {
			row.attributes["class"] = block.css_class;
		}
		if (!block.language.empty()) {
			row.attributes["language"] = block.language;
		}
		if (!block.src.empty()) {
			row.attributes["src"] = block.src;
		}
		if (!block.key.empty()) {
			row.attributes[DuckBlockVocabulary::ATTR_KEY] = block.key;
		}
		if (!block.page_number.empty()) {
			// The name duck_blocks_page_rows reads, so a page marker is queryable
			// rather than merely present.
			row.attributes["page_number"] = block.page_number;
		}
		if (!block.list_type.empty()) {
			// BOTH SPELLINGS, deliberately. attributes['ordered'] is the CANONICAL
			// name -- duck_block spec v1.0 documented it -- and 'list_type' is an
			// alias that arrived later with duck_block_utils' Pandoc reader. That
			// reader emitted only the alias for a while, so a consumer written
			// against the published v1 spec read nothing at all from a
			// Pandoc-produced list. Emitting both is what both upstream producers now
			// do; prefer `ordered` when writing new code against this output,
			// tolerate either when reading it.
			row.attributes[DuckBlockVocabulary::ATTR_ORDERED_LEGACY] =
			    block.list_type == DuckBlockVocabulary::LIST_TYPE_ORDERED ? "true" : "false";
			row.attributes[DuckBlockVocabulary::ATTR_LIST_TYPE] = block.list_type;
			if (!block.list_start.empty()) {
				row.attributes["start"] = block.list_start;
				row.attributes["number_style"] = block.number_style;
				row.attributes["number_delim"] = block.number_delim;
			}
		}
		// Every element carries a structural level; an inline is a CHILD of its
		// block.
		const int32_t block_level = block.level > 0 ? block.level : 1;
		row.level = block_level;
		rows.push_back(std::move(row));

		for (auto &inl : block.inlines) {
			Block child;
			// UNCONDITIONAL ENCODING_TEXT, and likewise derived from epub's own code:
			// the bind's inline loop never assigned encoding at all, so every child
			// took EpubRow's ENCODING_TEXT default. It could not have done otherwise --
			// EpubInline carries no encoding field to be conditional on. So epub's
			// children match rtf/odt/docx/org/rst/latex here and NOT mediawiki's,
			// whose MwInline does carry one and whose flatten is conditional on it.
			child.encoding = DuckBlockVocabulary::ENCODING_TEXT;
			child.kind = DuckBlockVocabulary::KIND_INLINE;
			child.element_type = inl.element_type;
			child.content = inl.content.empty() && !inl.content_present ? NullableString::Null() : inl.content;
			child.level = block_level + 1;
			child.element_order = order++;
			// href AND src ARE SEPARATE FIELDS on EpubInline, not an attributes map --
			// the one place epub's inline differs in shape from docx's and odt's, and
			// the reason this loop has two `if`s where theirs has a single
			// `child.attributes = inl.attributes`.
			if (!inl.href.empty()) {
				child.attributes["href"] = inl.href;
			}
			if (!inl.src.empty()) {
				child.attributes["src"] = inl.src;
			}
			rows.push_back(std::move(child));
		}
	}
	return rows;
}

//! The path form, a delegate for the same reason ParseEpubFile's is -- see the
//! lifetime note there. It goes through the `ByteSource` row builder rather than
//! through `ParseEpubFile(path, ...)`, so the row-building loop above has
//! exactly one caller shape.
std::vector<Block> ReadEpub(const std::string &path, ContainerStatus &status) {
	FileSource source(path);
	return ReadEpub(source, status);
}

} // namespace epub
} // namespace panduck
