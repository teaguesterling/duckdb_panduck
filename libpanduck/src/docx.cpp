#include "panduck/docx.hpp"

#include "panduck/block_json.hpp"
#include "panduck/container_status.hpp"
#include "panduck/doc_metadata.hpp"
#include "panduck/slugify.hpp"
#include "panduck/vocabulary.hpp"
#include "panduck/zip_container.hpp"

// <cstdint> for int32_t and <utility> for std::move/std::pair are NAMED HERE
// even though src/docx_reader.cpp never named them -- there they arrived through
// duckdb.hpp. <cctype> (isalpha/isdigit/tolower), <cstdlib> (atoi),
// <functional> (std::function, for the two recursive walkers) and <map> it did
// name, except <cstdlib>, which came in the same way. Declared rather than
// inherited, on textile's rule: what a file uses and what its includes promise
// should be the same set, and the next edit to block.hpp should not be able to
// break docx.
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <pugixml.hpp>
#include <string>
#include <utility>
#include <vector>

// The parse core and the row flattening, moved out of src/docx_reader.cpp
// (issue #104, L2). Behaviour unchanged: the edits are the namespace
// (duckdb::docx -> panduck::docx), DuckBlockTypes:: -> DuckBlockVocabulary::
// (the same constants; DuckBlockTypes merely adds the LogicalType/Value helpers
// that cannot cross the seam), DocxRow -> panduck::Block, duckdb::ZipContainer
// -> the non-throwing ::panduck::ZipContainer, and the three throws turned into
// ContainerStatus reports.
//
// THE FLATTEN WAS NOT A FUNCTION, as in rtf and odt. It lived INSIDE DocxBind,
// appending straight into `result->rows`, a DuckDB TableFunctionData member,
// along with `struct DocxRow`, a private copy of the duck_block row. The bind
// keeps the enablement check and the column schema and calls ReadDocx.

namespace panduck {
namespace docx {

namespace {

//! styleId -> style name, from word/styles.xml. Word writes localized names
//! ("Overskrift 1"), so the id is checked too; between them the common writers
//! are covered.
std::map<std::string, std::string> ParseStyleNames(const std::string &xml) {
	std::map<std::string, std::string> names;
	pugi::xml_document doc;
	if (!doc.load_buffer(xml.data(), xml.size())) {
		return names;
	}
	for (auto style : doc.child("w:styles").children("w:style")) {
		std::string id = style.attribute("w:styleId").value();
		std::string name = style.child("w:name").attribute("w:val").value();
		if (!id.empty()) {
			names[id] = name;
		}
	}
	return names;
}

//! Heading level from a "Heading 3"-ish string, or 0. Accepts "heading 3",
//! "Heading3" and "heading_20_3" -- the spellings the common writers actually
//! emit.
int HeadingLevelFromName(const std::string &raw) {
	std::string s;
	for (char c : raw) {
		s.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
	}
	auto pos = s.find(DuckBlockVocabulary::TYPE_HEADING);
	if (pos == std::string::npos) {
		return 0;
	}
	for (size_t i = pos + 7; i < s.size(); i++) {
		if (std::isdigit(static_cast<unsigned char>(s[i]))) {
			int level = s[i] - '0';
			return (level >= 1 && level <= 6) ? level : 0;
		}
		if (s[i] != ' ' && s[i] != '_' && !std::isdigit(static_cast<unsigned char>(s[i]))) {
			// "Heading" with no number, or "HeadingChar" -- not a numbered heading.
			if (!std::isalpha(static_cast<unsigned char>(s[i]))) {
				continue;
			}
			return 0;
		}
	}
	return 0;
}

struct RunFormat {
	bool bold = false, italic = false, underline = false, strike = false;
	bool code = false, superscript = false, subscript = false;

	bool Plain() const {
		return !bold && !italic && !underline && !strike && !code && !superscript && !subscript;
	}
	//! duck_block's inline vocabulary is flat, so a run carrying several
	//! attributes is reported by its strongest. Documented limitation, matching
	//! the RTF reader.
	std::string ElementType() const {
		// Code outranks the toggles: pandoc marks a verbatim run with the
		// VerbatimChar character style, and the theme behind it may also set a
		// face. The verbatim-ness is the property that carries meaning.
		if (code) {
			return DuckBlockVocabulary::INLINE_CODE;
		}
		if (superscript) {
			return DuckBlockVocabulary::INLINE_SUPERSCRIPT;
		}
		if (subscript) {
			return DuckBlockVocabulary::INLINE_SUBSCRIPT;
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

//! A w:rPr toggle is on unless it explicitly says otherwise: <w:b/> means bold,
//! and <w:b w:val="0"/> means not. Treating presence alone as true would make
//! every explicitly-disabled run bold.
bool ToggleOn(const pugi::xml_node &rpr, const char *tag) {
	auto node = rpr.child(tag);
	if (!node) {
		return false;
	}
	std::string val = node.attribute("w:val").value();
	return val.empty() || (val != "0" && val != "false" && val != "none");
}

int ParagraphHeadingLevel(const pugi::xml_node &ppr, const std::map<std::string, std::string> &styles) {
	if (!ppr) {
		return 0;
	}
	// Mechanism 1: an explicit outline level. LibreOffice writes this and no
	// pStyle.
	auto outline = ppr.child("w:outlineLvl");
	if (outline) {
		std::string val = outline.attribute("w:val").value();
		if (!val.empty()) {
			int level = std::atoi(val.c_str()) + 1;
			if (level >= 1 && level <= 6) {
				return level;
			}
		}
	}
	// Mechanism 2: a paragraph style named "Heading N". pandoc writes this and no
	// outlineLvl. Resolve through styles.xml, falling back to the id itself.
	auto pstyle = ppr.child("w:pStyle");
	if (pstyle) {
		std::string id = pstyle.attribute("w:val").value();
		auto it = styles.find(id);
		if (it != styles.end()) {
			int level = HeadingLevelFromName(it->second);
			if (level > 0) {
				return level;
			}
		}
		return HeadingLevelFromName(id);
	}
	return 0;
}

} // namespace

//! docProps/core.xml as `value` elements, appended after the blocks.
//!
//! Every field here EXCEEDS pandoc, which extracts nothing from DOCX -- see
//! doc_metadata.hpp. Each carries attributes['source_type'] with its original
//! spelling so a consumer can tell format-derived metadata from pandoc-derived,
//! which is the condition the approval to exceed came with.
void CollectDocxMetadata(const std::string &core_xml, std::vector<DocxBlock> &out) {
	if (core_xml.empty()) {
		return;
	}
	pugi::xml_document doc;
	if (!doc.load_buffer(core_xml.data(), core_xml.size())) {
		// A malformed metadata part must not fail the document. The body is what
		// the caller asked for; metadata is enrichment, and losing it is a smaller
		// harm than refusing a file whose prose reads perfectly.
		return;
	}
	auto props = doc.child("cp:coreProperties");
	if (!props) {
		return;
	}
	std::map<std::string, std::pair<std::string, std::string>> found; // key -> {text, source}
	for (auto &field : DOCX_CORE_FIELDS) {
		auto node = props.child(field.source);
		if (!node) {
			continue;
		}
		auto text = TrimMetaText(node.child_value());
		if (text.empty()) {
			// EMPTY FIELDS ARE SKIPPED HERE, and this is the one place that differs
			// from the EPUB/LaTeX/RTF readers, deliberately.
			//
			// The ruling is "an empty field is still a field", and its stated ground
			// is that "emitting nothing would discard a fact PANDOC PRESERVED" --
			// pandoc emits the key with an empty value, so a reader mirrors it. That
			// reasoning is about MIRRORING, and pandoc extracts nothing at all from
			// DOCX and ODT, so there is no empty field of pandoc's to mirror and
			// nothing is being discarded.
			//
			// THAT GROUND WAS INCOMPLETE, and the ruling's second one has to be
			// answered on its own terms: a consumer cannot recover "the author
			// declared a title and left it blank" from silence. That argument never
			// mentions pandoc, so pandoc's absence does not dispose of it.
			//
			// Answered directly it points the same way and gives a better rule than
			// "docx and odt are different": PRESENT-AND-EMPTY CARRIES INFORMATION
			// ONLY WHEN PRESENCE IS A CHOICE. Emit an empty field when its presence
			// is authorial; skip it when the format's writer emits the element
			// unconditionally. That yields this behaviour here and the opposite for
			// YAML and Org, from one principle rather than an exception.
			//
			// MEASURED ACROSS TWO INDEPENDENT PRODUCERS rather than assumed from one:
			//
			//     LibreOffice  dc:title, dc:creator, dc:subject, dc:description  all
			//     EMPTY Pandoc       dc:title, dc:creator EMPTY; subject/description
			//     ABSENT
			//
			// Both write an empty title and creator into every file, so presence
			// there is a constant rather than an authorial act. Emitting them would
			// put four empty rows in every document and invite exactly the misreading
			// the original rule protects against -- a deliberate blanking that never
			// happened.
			//
			// BOUNDED DELIBERATELY: Word and Pages are UNMEASURED. If some producer
			// writes <dc:title/> only when a title was set and then cleared, the
			// element IS authorial in those files and this skip is wrong for them. A
			// reader cannot see which producer wrote a file, so per-format is the
			// implementable approximation. Recorded as a measurement about named
			// producers rather than a law, so it can be revisited instead of
			// inherited.
			continue;
		}
		found[field.key] = {text, field.source};
	}
	for (auto &kv : found) {
		DocxBlock block;
		block.kind = DuckBlockVocabulary::KIND_VALUE;
		block.element_type = DuckBlockVocabulary::VALUE_INLINES;
		block.key = kv.first;
		block.source_type = kv.second.second;
		if (!kv.second.first.empty()) { // always true here; see the skip above
			DocxInline run;
			run.element_type = DuckBlockVocabulary::INLINE_TEXT;
			run.content = kv.second.first;
			block.inlines.push_back(std::move(run));
		}
		out.push_back(std::move(block));
	}
}

std::vector<DocxBlock> ParseDocxFile(ByteSource &source, ContainerStatus &status) {
	status = ContainerStatus();
	// THE NON-THROWING ZipContainer. The src/ wrapper this used to name
	// (duckdb::ZipContainer, constructed with the reader name so it could build a
	// message) raises IOException on a bad open and InvalidInputException from
	// ReadRequired. Behind the seam neither type exists, so the open is TESTED and
	// the required member read through a plain Read -- the two throws become the
	// first two ContainerStatus codes and src/docx_reader.cpp raises exactly what
	// it raised before. The reader name is gone from this side entirely: it is the
	// name of a DuckDB table function.
	::panduck::ZipContainer zip(source);
	if (!zip.IsOpen()) {
		status = ContainerStatus::NotAZip();
		return std::vector<DocxBlock>();
	}
	std::string document_xml;
	if (!zip.Read("word/document.xml", document_xml)) {
		status = ContainerStatus::MissingMember("word/document.xml");
		return std::vector<DocxBlock>();
	}
	// OPTIONAL. A document with no lists has no numbering part, and -- measured
	// on test/fixtures/libreoffice_outlinelvl.docx -- a document CAN carry
	// w:numPr and still have none, because numId 0 means "no numbering" rather
	// than "numbering zero". Pandoc makes those paragraphs, and so does this
	// reader.
	std::string numbering_xml;
	zip.Read("word/numbering.xml", numbering_xml);
	// An image's <a:blip r:embed="rIdN"> names a RELATIONSHIP, not a file; the
	// target lives in the rels part. A footnote's body lives in its own part too,
	// keyed by w:id.
	std::string rels_xml, footnotes_xml;
	zip.Read("word/_rels/document.xml.rels", rels_xml);
	zip.Read("word/footnotes.xml", footnotes_xml);
	std::string styles_xml;
	zip.Read("word/styles.xml",
	         styles_xml); // optional: a minimal DOCX may omit it

	auto styles = ParseStyleNames(styles_xml);

	// OPTIONAL: a DOCX need not carry docProps/core.xml, and a missing part is
	// not an error -- it is a document that declared no metadata.
	std::string core_xml;
	zip.Read("docProps/core.xml", core_xml);

	pugi::xml_document doc;
	// parse_ws_pcdata is REQUIRED, not a tuning knob. pandoc emits inter-word
	// spacing as separate runs whose only content is a space: <w:t
	// xml:space="preserve"> </w:t>. pugixml's default flags discard
	// whitespace-only text nodes, so those runs came back empty and were skipped,
	// welding "with" and "bold" into "withbold". The document says
	// xml:space="preserve"; honouring that is the reader's job.
	auto parsed =
	    doc.load_buffer(document_xml.data(), document_xml.size(), pugi::parse_default | pugi::parse_ws_pcdata);
	if (!parsed) {
		status = ContainerStatus::MalformedXml("word/document.xml", parsed.description());
		return std::vector<DocxBlock>();
	}

	// numId -> per-ilvl orderedness, resolved through abstractNumId. A numId that
	// does not resolve here is NOT a list -- see the numbering_xml comment above.
	std::map<int, std::map<int, bool>> num_ordered;
	pugi::xml_document num_doc;
	if (!numbering_xml.empty() &&
	    num_doc.load_buffer(numbering_xml.data(), numbering_xml.size(), pugi::parse_default)) {
		auto num_root = num_doc.child("w:numbering");
		std::map<int, std::map<int, bool>> abstract;
		for (auto an : num_root.children("w:abstractNum")) {
			int aid = an.attribute("w:abstractNumId").as_int(-1);
			for (auto lvl : an.children("w:lvl")) {
				int ilvl = lvl.attribute("w:ilvl").as_int(0);
				std::string fmt = lvl.child("w:numFmt").attribute("w:val").value();
				// Everything that is not a bullet is a numbering scheme -- decimal,
				// lowerRoman, upperLetter and the rest -- so the test is against
				// `bullet` rather than for a list of ordered spellings that would need
				// extending per format.
				abstract[aid][ilvl] = (fmt != "bullet" && !fmt.empty());
			}
		}
		for (auto n : num_root.children("w:num")) {
			int nid = n.attribute("w:numId").as_int(-1);
			int aid = n.child("w:abstractNumId").attribute("w:val").as_int(-1);
			auto it = abstract.find(aid);
			if (nid > 0 && it != abstract.end()) {
				num_ordered[nid] = it->second;
			}
		}
	}

	// A w:tbl is a SIBLING of w:p, and this loop used to iterate
	// `body.children("w:p")` -- so a table was not flattened, it was NEVER SEEN.
	// Every cell's text vanished with it, which is content loss rather than a
	// structure gap. Measured against pandoc, which reports Table for the same
	// file.
	auto para_text = [](const pugi::xml_node &p) {
		std::string out;
		for (auto t : p.select_nodes(".//w:t")) {
			out += t.node().text().get();
		}
		return out;
	};

	// rId -> target path, so an image can report the file it actually points at
	// rather than an opaque relationship id no consumer can resolve.
	std::map<std::string, std::string> rels;
	pugi::xml_document rels_doc;
	if (!rels_xml.empty() && rels_doc.load_buffer(rels_xml.data(), rels_xml.size())) {
		for (auto rel : rels_doc.child("Relationships").children("Relationship")) {
			rels[rel.attribute("Id").value()] = rel.attribute("Target").value();
		}
	}

	// footnote id -> flattened text.
	std::map<std::string, std::string> footnotes;
	pugi::xml_document fn_doc;
	if (!footnotes_xml.empty() &&
	    fn_doc.load_buffer(footnotes_xml.data(), footnotes_xml.size(), pugi::parse_default | pugi::parse_ws_pcdata)) {
		for (auto fn : fn_doc.child("w:footnotes").children("w:footnote")) {
			// SEPARATOR AND CONTINUATION footnotes are not content: Word stores the
			// rule drawn above a footnote block as footnotes with w:type. Reading
			// them would put a stray empty note in every document that has any
			// footnote at all.
			std::string type = fn.attribute("w:type").value();
			if (!type.empty() && type != "normal") {
				continue;
			}
			std::string text;
			for (auto t : fn.select_nodes(".//w:t")) {
				text += t.node().text().get();
			}
			size_t b = text.find_first_not_of(" \t\n");
			if (b != std::string::npos) {
				size_t e = text.find_last_not_of(" \t\n");
				footnotes[fn.attribute("w:id").value()] = text.substr(b, e - b + 1);
			}
		}
	}

	std::vector<DocxBlock> blocks;
	auto body = doc.child("w:document").child("w:body");
	// The TYPE of each currently-open list, not merely how many are open. A
	// bullet list following an ordered one at the SAME depth is a different list,
	// and comparing depth alone silently swallows the second into the first --
	// measured on a generated fixture, where `- plain bullet` after `1. 2. 3.`
	// became a fourth ordered item.
	std::vector<bool> open_ordered;
	//! Body paragraphs styled as document metadata: {index in `blocks`, its
	//! text}.
	std::vector<std::pair<size_t, std::string>> meta_styled;

	// <w:sdt> IS A CONTENT CONTROL, and it WRAPS block content in <w:sdtContent>.
	// Word emits them for form fields, citations, tables of contents and any
	// structured region, so they are ordinary in real documents rather than
	// exotic. A paragraph inside one is not a child of the body, and this loop
	// skipped it outright: the whole paragraph, text and all, never reached the
	// output.
	//
	// Same class as the <w:hyperlink> bug -- a wrapper between the container and
	// the thing being looked for. Flattened here so every later stage sees a
	// plain block sequence.
	std::vector<pugi::xml_node> body_nodes;
	std::function<void(pugi::xml_node)> flatten_blocks = [&](pugi::xml_node parent) {
		for (auto n : parent.children()) {
			if (std::string(n.name()) == "w:sdt") {
				flatten_blocks(n.child("w:sdtContent"));
			} else {
				body_nodes.push_back(n);
			}
		}
	};
	flatten_blocks(body);

	for (auto node : body_nodes) {
		std::string node_name = node.name();
		if (node_name == "w:tbl") {
			// A table ends any open list -- OOXML permits the nesting and no consumer
			// wants a table as a list item.
			open_ordered.clear();
			std::vector<std::string> headers;
			std::vector<std::vector<std::string>> rows;
			for (auto tr : node.children("w:tr")) {
				std::vector<std::string> cells;
				for (auto tc : tr.children("w:tc")) {
					std::string cell;
					for (auto p : tc.children("w:p")) {
						if (!cell.empty()) {
							cell += " ";
						}
						cell += para_text(p);
					}
					cells.push_back(cell);
				}
				// THE HEADER ROW is the one marked w:tblHeader, and only that. Treating
				// the first row as a header unconditionally invents one for every
				// headerless table -- pandoc reports an empty header for those, and so
				// does this.
				bool is_header = tr.child("w:trPr").child("w:tblHeader") || tr.select_node(".//w:tblHeader").node();
				if (is_header && headers.empty()) {
					headers = cells;
				} else {
					rows.push_back(cells);
				}
			}
			DocxBlock t;
			t.element_type = DuckBlockVocabulary::TYPE_TABLE;
			t.level = 1;
			t.encoding = DuckBlockVocabulary::ENCODING_JSON;
			t.content = BuildTableJson(headers, rows);
			blocks.push_back(std::move(t));
			continue;
		}
		if (node_name != "w:p") {
			continue;
		}
		auto para = node;
		auto ppr = para.child("w:pPr");
		int level = ParagraphHeadingLevel(ppr, styles);

		// LIST MEMBERSHIP. A w:numPr whose numId resolves in numbering.xml; ilvl
		// gives depth.
		int list_depth = 0;
		bool list_ordered = false;
		auto numpr = ppr.child("w:numPr");
		if (numpr && level == 0) {
			int nid = numpr.child("w:numId").attribute("w:val").as_int(0);
			int ilvl = numpr.child("w:ilvl").attribute("w:val").as_int(0);
			auto it = num_ordered.find(nid);
			if (nid > 0 && it != num_ordered.end()) {
				list_depth = ilvl + 1;
				auto lit = it->second.find(ilvl);
				list_ordered = lit != it->second.end() && lit->second;
			}
		}

		// BLOCKQUOTE. Either a quote paragraph style, or indentation with no
		// numbering -- which is how LibreOffice marks one, measured: w:ind
		// w:left="720" and pStyle "Normal". 720 twentieths of a point is half an
		// inch, Word's default quote indent.
		std::string pstyle_name = ppr.child("w:pStyle").attribute("w:val").value();
		// THE CLASS THE DOCUMENT GAVE THIS PARAGRAPH (#182): its style NAME, as
		// styles.xml spells it ("Block Text"), slugged. The id is the fallback for a
		// style styles.xml does not list. No pStyle, no class.
		std::string para_class;
		if (!pstyle_name.empty()) {
			auto sit = styles.find(pstyle_name);
			para_class = ClassSlug(sit != styles.end() && !sit->second.empty() ? sit->second : pstyle_name);
		}
		bool quote_style = pstyle_name == "BlockText" || pstyle_name == "Quote" || pstyle_name == "IntenseQuote" ||
		                   pstyle_name == "BlockQuote";
		int ind_left = ppr.child("w:ind").attribute("w:left").as_int(0);
		bool is_quote = level == 0 && list_depth == 0 && (quote_style || ind_left >= 720);

		struct Run {
			RunFormat fmt;
			std::string text;
			//! Non-empty when this run is NOT a formatted text span -- an image or a
			//! footnote reference, which carry an element_type of their own rather
			//! than one derived from character formatting.
			std::string special_type;
			std::map<std::string, std::string> attrs;
			//! An image's alt text. Not `text`: that is summed into the paragraph's
			//! own text, and an image's description is not the paragraph's words.
			std::string alt;
			//! The image's descr attribute was written, even as descr="" (#107).
			bool alt_present = false;
		};
		std::vector<Run> runs;
		bool any_format = false;

		// A RUN IS NOT ALWAYS A DIRECT CHILD OF THE PARAGRAPH. <w:hyperlink> WRAPS
		// its runs, so iterating children("w:r") never visits them: measured on a
		// pandoc-written DOCX, "and a [link](https://example.com)." read back as
		// "and a ." -- the anchor text gone from the output entirely, not merely
		// unmarked. That is DATA LOSS, which is a different failure from ODT's,
		// where the text survives and only the href is dropped. pandoc marks a code
		// listing with the SourceCode paragraph style. Captured before the run walk
		// because <w:br/> inside such a paragraph is a real newline rather than the
		// space it means in prose -- flattening it would run the listing's lines
		// together.
		bool is_code_para = pstyle_name == "SourceCode" || pstyle_name == "PreformattedText";

		auto process_run = [&](pugi::xml_node run, const std::string &link_href) {
			RunFormat fmt;
			auto rpr = run.child("w:rPr");
			if (rpr) {
				fmt.bold = ToggleOn(rpr, "w:b");
				fmt.italic = ToggleOn(rpr, "w:i");
				fmt.underline = static_cast<bool>(rpr.child("w:u"));
				fmt.strike = ToggleOn(rpr, "w:strike");
				// INLINE CODE is a character STYLE, not a toggle: pandoc writes
				// <w:rStyle w:val="VerbatimChar"/>. Without this a `verbatim` run read
				// back as ordinary text, indistinguishable from the prose around it.
				std::string rstyle = rpr.child("w:rStyle").attribute("w:val").value();
				fmt.code = rstyle == "VerbatimChar" || rstyle == "SourceText" || rstyle == "Code";
				// SUB/SUPERSCRIPT is a vertical alignment. H~2~O flattened to "H2O",
				// which is not wrong so much as no longer chemistry.
				std::string valign = rpr.child("w:vertAlign").attribute("w:val").value();
				fmt.superscript = valign == "superscript";
				fmt.subscript = valign == "subscript";
			}
			std::string text;
			for (auto child : run.children()) {
				std::string tag = child.name();
				if (tag == "w:t") {
					text += child.text().get();
				} else if (tag == "w:tab") {
					text += "\t";
				} else if (tag == "w:br" || tag == "w:cr") {
					text += is_code_para ? "\n" : " ";
				}
			}

			// AN IMAGE. <w:drawing> ... <a:blip r:embed="rIdN">, and rIdN is a
			// RELATIONSHIP rather than a path -- resolved through document.xml.rels
			// so the emitted src is a file a consumer can find, not an id only Word
			// understands.
			auto blip = run.select_node(".//a:blip").node();
			if (blip) {
				std::string rid = blip.attribute("r:embed").value();
				if (rid.empty()) {
					rid = blip.attribute("r:link").value();
				}
				auto rit = rels.find(rid);
				Run img;
				img.special_type = DuckBlockVocabulary::INLINE_IMAGE;
				if (rit != rels.end()) {
					img.attrs["src"] = rit->second;
				}
				// ALT TEXT AND TITLE. Both sit on <wp:docPr descr= title=>, beside the
				// <a:blip>. An empty string is no text, so it adds nothing to the row.
				auto doc_pr = run.select_node(".//wp:docPr").node();
				img.alt = doc_pr.attribute("descr").value();
				img.alt_present = static_cast<bool>(doc_pr.attribute("descr"));
				std::string title = doc_pr.attribute("title").value();
				if (!title.empty()) {
					img.attrs["title"] = title;
				}
				// An image forces the paragraph to emit INLINES rather than flatten, or
				// the image is dropped in favour of the surrounding text.
				any_format = true;
				runs.push_back(std::move(img));
			}

			// A FOOTNOTE REFERENCE. The body lives in footnotes.xml, keyed by w:id,
			// so the note carries its TEXT rather than a number the reader would have
			// to resolve.
			auto fnref = run.child("w:footnoteReference");
			if (fnref) {
				std::string id = fnref.attribute("w:id").value();
				auto fit = footnotes.find(id);
				Run note;
				note.special_type = DuckBlockVocabulary::INLINE_NOTE;
				if (fit != footnotes.end()) {
					note.text = fit->second;
				}
				any_format = true;
				runs.push_back(std::move(note));
			}

			if (text.empty()) {
				return;
			}

			// A LINK carries its own element_type and href rather than being folded
			// into the surrounding text, so the URL survives into attributes where a
			// consumer can use it.
			if (!link_href.empty()) {
				Run link;
				link.special_type = DuckBlockVocabulary::INLINE_LINK;
				link.attrs["href"] = link_href;
				link.text = text;
				any_format = true;
				runs.push_back(std::move(link));
				return;
			}
			if (!fmt.Plain()) {
				any_format = true;
			}
			if (!runs.empty() && runs.back().special_type.empty() &&
			    runs.back().fmt.ElementType() == fmt.ElementType()) {
				runs.back().text += text;
			} else {
				// By name, not Run {fmt, text}: the default initializer on alt_present makes
				// Run a non-aggregate under C++11, which libpanduck builds with.
				Run run;
				run.fmt = fmt;
				run.text = text;
				runs.push_back(std::move(run));
			}
		};

		// A RUN IS REACHED THROUGH ANY NUMBER OF WRAPPERS, so this descends rather
		// than listing direct children. Probed against a hand-built document:
		// <w:ins> lost the inserted words ("before INSERTED after" read back as
		// "before  after"), <w:smartTag> and <w:fldSimple> lost theirs entirely.
		// Tracked changes and fields are not edge cases -- a reviewed document is
		// full of the first and any cross-reference or page number is the second.
		//
		// <w:del> is deliberately NOT transparent: it holds <w:delText>, text the
		// author REMOVED. Descending into it would resurrect deleted content into
		// the document, which is a worse failure than dropping it.
		std::function<void(pugi::xml_node, const std::string &)> walk_inline = [&](pugi::xml_node parent,
		                                                                           const std::string &href) {
			for (auto child : parent.children()) {
				std::string ctag = child.name();
				if (ctag == "w:r") {
					process_run(child, href);
				} else if (ctag == "w:hyperlink") {
					// r:id resolves through document.xml.rels, as an image's r:embed
					// does.
					std::string link;
					auto hit = rels.find(child.attribute("r:id").value());
					if (hit != rels.end()) {
						link = hit->second;
					}
					if (link.empty()) {
						// w:anchor is an internal bookmark rather than a URL -- the
						// same-document target a cross-reference or TOC entry uses.
						std::string anchor = child.attribute("w:anchor").value();
						if (!anchor.empty()) {
							link = "#" + anchor;
						}
					}
					walk_inline(child, link);
				} else if (ctag == "w:ins" || ctag == "w:smartTag" || ctag == "w:fldSimple" || ctag == "w:sdt" ||
				           ctag == "w:sdtContent" || ctag == "w:bdo" || ctag == "w:dir") {
					// Transparent: these carry no text of their own, only runs.
					walk_inline(child, href);
				}
			}
		};
		walk_inline(para, "");

		std::string all;
		for (auto &r : runs) {
			all += r.text;
		}
		auto begin = all.find_first_not_of(" \t\n");
		if (begin == std::string::npos) {
			// A paragraph whose ONLY content is an image has no text at all, and
			// skipping whitespace-only paragraphs used to drop it. An image is
			// content.
			bool has_special = false;
			for (auto &r : runs) {
				if (!r.special_type.empty()) {
					has_special = true;
				}
			}
			if (!has_special) {
				continue;
			}
			all.clear();
		}
		std::string trimmed;
		if (begin != std::string::npos) {
			auto end = all.find_last_not_of(" \t\n");
			trimmed = all.substr(begin, end - begin + 1);
		}

		// Open and close lists around the run of items, so `list` wraps its
		// `list_item`s the way every other panduck reader emits them. A type change
		// at the innermost depth closes that list so a new one opens.
		if (list_depth > 0 && open_ordered.size() == static_cast<size_t>(list_depth) &&
		    open_ordered.back() != list_ordered) {
			open_ordered.pop_back();
		}
		while (open_ordered.size() > static_cast<size_t>(list_depth)) {
			open_ordered.pop_back();
		}
		while (open_ordered.size() < static_cast<size_t>(list_depth)) {
			DocxBlock l;
			l.element_type = DuckBlockVocabulary::TYPE_LIST;
			l.level = 2 * static_cast<int>(open_ordered.size()) + 1;
			l.list_type = list_ordered ? DuckBlockVocabulary::LIST_TYPE_ORDERED : DuckBlockVocabulary::LIST_TYPE_BULLET;
			blocks.push_back(std::move(l));
			open_ordered.push_back(list_ordered);
		}

		// TITLE / AUTHOR / DATE ARE DOCUMENT METADATA, NOT PROSE. Both writers
		// style them as ordinary paragraphs at the top of the body, and this reader
		// emitted them TWICE: once as body text and again as `value` metadata read
		// from the properties part. pandoc's body for the same file starts at the
		// first real heading.
		//
		// Duplication is invisible to every check here -- the conformance and
		// write-back checks see a valid paragraph, and the word-loss check only
		// looks for ABSENCE. It took comparing one logical document across nine
		// readers to see it.
		//
		// The index is recorded rather than the block dropped outright: a
		// Title-styled paragraph in a document whose properties part carries no
		// title is the only copy of that text, and dropping it unconditionally
		// would trade a duplicate for a deletion. The match is confirmed against
		// the metadata below.
		if ((pstyle_name == "Title" || pstyle_name == "Author" || pstyle_name == "Subtitle" || pstyle_name == "Date") &&
		    list_depth == 0 && level == 0 && !trimmed.empty()) {
			meta_styled.push_back({blocks.size(), trimmed});
		}

		// A CODE BLOCK. Consecutive SourceCode paragraphs are one listing: pandoc's
		// DOCX writer splits a fenced block across paragraphs, so emitting one
		// block each would report several listings where the document has one.
		// `all` rather than `trimmed`, because the leading spaces are the
		// indentation.
		if (is_code_para && list_depth == 0) {
			if (!blocks.empty() && blocks.back().element_type == DuckBlockVocabulary::TYPE_CODE) {
				blocks.back().content += "\n" + all;
			} else {
				DocxBlock code;
				code.element_type = DuckBlockVocabulary::TYPE_CODE;
				code.content = all;
				if (!para_class.empty()) {
					code.attributes["class"] = para_class;
				}
				blocks.push_back(std::move(code));
			}
			continue;
		}

		// A DEFINITION LIST. pandoc writes DefinitionTerm / Definition paragraph
		// styles, which read back as two unrelated paragraphs -- the words
		// survived, the pairing did not. Emitted in the list/list_item + `role`
		// shape the other readers use.
		bool is_def_term = pstyle_name == "DefinitionTerm";
		bool is_def_body = pstyle_name == "Definition";
		if ((is_def_term || is_def_body) && list_depth == 0 && level == 0) {
			bool open = !blocks.empty() && blocks.back().element_type == DuckBlockVocabulary::TYPE_LIST_ITEM &&
			            blocks.back().attributes.count("role") > 0;
			if (!open) {
				DocxBlock l;
				l.element_type = DuckBlockVocabulary::TYPE_LIST;
				l.level = 1;
				blocks.push_back(std::move(l));
			}
			DocxBlock item;
			item.element_type = DuckBlockVocabulary::TYPE_LIST_ITEM;
			item.level = 2;
			item.content = trimmed;
			item.attributes["role"] = is_def_term ? "term" : "definition";
			if (!para_class.empty()) {
				item.attributes["class"] = para_class;
			}
			blocks.push_back(std::move(item));
			continue;
		}

		DocxBlock block;
		if (level > 0) {
			block.element_type = DuckBlockVocabulary::TYPE_HEADING;
			block.heading_level = level;
		} else if (list_depth > 0) {
			block.element_type = DuckBlockVocabulary::TYPE_LIST_ITEM;
			block.level = 2 * list_depth;
		} else if (is_quote) {
			DocxBlock q;
			q.element_type = DuckBlockVocabulary::TYPE_BLOCKQUOTE;
			q.level = 1;
			blocks.push_back(std::move(q));
			block.element_type = DuckBlockVocabulary::TYPE_PARAGRAPH;
			block.level = 2;
		} else {
			block.element_type = DuckBlockVocabulary::TYPE_PARAGRAPH;
		}
		// On the styled paragraph itself, never on a container built around it.
		if (!para_class.empty()) {
			block.attributes["class"] = para_class;
		}

		// Character formatting inside a heading is presentational -- writers bold
		// heading text as part of the heading style -- so headings always flatten.
		// Leaving content NULL would make a table of contents built from `content`
		// come back empty.
		if (!any_format || level > 0) {
			block.content = trimmed;
		} else {
			for (auto &r : runs) {
				DocxInline inl;
				inl.element_type = r.special_type.empty() ? r.fmt.ElementType() : r.special_type;
				inl.content = r.alt.empty() ? r.text : r.alt;
				inl.attributes = r.attrs;
				inl.content_present = r.alt_present;
				block.inlines.push_back(std::move(inl));
			}
		}
		blocks.push_back(std::move(block));
	}
	// AFTER the blocks -- spec 6.2 makes body-then-metadata a contract.
	CollectDocxMetadata(core_xml, blocks);
	DropDuplicatedMetadataParagraphs(blocks, meta_styled);
	return blocks;
}

//! The path form, which is now a DELEGATE and nothing else (issue #120 step 2).
//!
//! THE `FileSource` IS A LOCAL, and that is the lifetime rule rather than a
//! shortcut: `ZipContainer` holds its source by reference and reads members on
//! demand, so the source must outlive every read. It does -- the whole parse
//! happens inside the call below -- and it is destroyed, closing the file, when
//! this function returns. `FileSource` never throws on a missing path; its
//! `Size()` is then 0, `mz_zip_reader_init` refuses an archive that small, and
//! the overload reports `NotAZip`, which is byte-for-byte the behaviour this
//! function had when it called `ZipContainer(path)` itself.
std::vector<DocxBlock> ParseDocxFile(const std::string &path, ContainerStatus &status) {
	FileSource source(path);
	return ParseDocxFile(source, status);
}

//! Flatten format-shaped blocks into duck_block rows.
//!
//! LIFTED OUT OF DocxBind, where it was fused into the DuckDB bind rather than
//! sitting after the parse core as a `BuildRows` free function. It names no
//! DuckDB type -- only vocabulary constants -- and moving it is what lets a
//! non-DuckDB consumer get rows at all.
std::vector<Block> ReadDocx(ByteSource &source, ContainerStatus &status) {
	std::vector<Block> rows;
	int32_t order = 0;
	for (auto &block : ParseDocxFile(source, status)) {
		Block row;
		row.kind = block.kind.empty() ? DuckBlockVocabulary::KIND_BLOCK : block.kind;
		if (!block.key.empty()) {
			row.attributes[DuckBlockVocabulary::ATTR_KEY] = block.key;
		}
		if (!block.source_type.empty()) {
			row.attributes[DuckBlockVocabulary::ATTR_SOURCE_TYPE] = block.source_type;
		}
		row.element_type = block.element_type;
		// '' where the source wrote an empty value, NULL only where it wrote none (#107).
		row.content = block.content.empty() ? NullableString::Null() : block.content;
		row.element_order = order++;
		if (block.heading_level > 0) {
			row.attributes[DuckBlockVocabulary::ATTR_HEADING_LEVEL] = std::to_string(block.heading_level);
			// THE ANCHOR (#85), pandoc's identifier from the flattened title -- measured
			// against pandoc 3.1.3 on every heading in the fixtures, which take no id
			// from a bookmark. slugify.hpp holds the rule. rst, textile and mediawiki
			// already emitted it, so doc_section found a heading by anchor in those
			// formats and not in this one.
			if (!block.content.empty()) {
				row.attributes["id"] = HeadingSlug(block.content, '-');
			}
		}
		// ENCODING SET EXPLICITLY, not defaulted, and DERIVED FROM DOCX'S OWN BIND.
		// DocxRow declared `std::string encoding = DuckBlockTypes::ENCODING_TEXT;`
		// and the loop's whole contribution was
		// `if (!block.encoding.empty()) { row.encoding = block.encoding; }`.
		// panduck::Block defaults encoding to the EMPTY STRING -- a shared
		// vocabulary type should not carry one format's default -- so transcribing
		// that `if` alone would have blanked the encoding on every docx row: no
		// compile error, and the SQL suite asserts encoding in only a few places.
		// The ternary is the two spellings made equivalent. Ninth reader in a row.
		row.encoding = block.encoding.empty() ? DuckBlockVocabulary::ENCODING_TEXT : block.encoding;
		if (!block.list_type.empty()) {
			// Both spellings, as every panduck reader emits.
			row.attributes[DuckBlockVocabulary::ATTR_LIST_TYPE] = block.list_type;
			row.attributes[DuckBlockVocabulary::ATTR_ORDERED_LEGACY] =
			    block.list_type == DuckBlockVocabulary::LIST_TYPE_ORDERED ? "true" : "false";
		}
		// Reader-specific keys LAST, and only where absent, so one cannot displace
		// a derived entry.
		for (auto &kv : block.attributes) {
			row.attributes.emplace(kv.first, kv.second);
		}
		// EVERY ELEMENT CARRIES A STRUCTURAL LEVEL. Top level is 1; an inline is a
		// CHILD of its block, so it is one deeper. This reader emits containers, so
		// the level comes from the block rather than being fixed at 1.
		//
		// THE SECOND HALF OF THIS COMMENT WAS STALE and is corrected rather than
		// carried: it said "this reader emits no containers, so every block sits at
		// 1 and every inline at 2". It does emit containers -- DocxBlock::level's own
		// doc comment says "This reader emits containers now", the blockquote branch
		// pushes a TYPE_BLOCKQUOTE at 1 and its paragraph at 2, and the list branch
		// sets `2 * depth`. Exactly the stale comment rtf carried, in the same
		// place, for the same reason: a wrong comment is only wrong.
		const int32_t block_level = block.level > 0 ? block.level : 1;
		row.level = block_level;
		rows.push_back(std::move(row));

		for (auto &inl : block.inlines) {
			Block child;
			// UNCONDITIONAL ENCODING_TEXT, and likewise derived from docx's own code:
			// the bind's inline loop never assigned encoding at all, so every child
			// took DocxRow's ENCODING_TEXT default. It could not have done otherwise --
			// DocxInline carries no encoding field to be conditional on. So docx's
			// children match rtf/odt/org/rst/latex here and NOT mediawiki's, whose
			// MwInline does carry one and whose flatten is therefore conditional on it.
			child.encoding = DuckBlockVocabulary::ENCODING_TEXT;
			child.kind = DuckBlockVocabulary::KIND_INLINE;
			child.element_type = inl.element_type;
			child.content = inl.content.empty() && !inl.content_present ? NullableString::Null() : inl.content;
			child.attributes = inl.attributes;
			child.level = block_level + 1;
			child.element_order = order++;
			rows.push_back(std::move(child));
		}
	}
	return rows;
}

//! The path form, a delegate for the same reason ParseDocxFile's is -- see the
//! lifetime note there. It goes through the `ByteSource` row builder rather than
//! through `ParseDocxFile(path, ...)`, so the row-building loop above has
//! exactly one caller shape.
std::vector<Block> ReadDocx(const std::string &path, ContainerStatus &status) {
	FileSource source(path);
	return ReadDocx(source, status);
}

} // namespace docx
} // namespace panduck
