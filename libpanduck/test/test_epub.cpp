#ifdef PANDUCK_WITH_EPUB

#include "panduck/container_status.hpp"
#include "panduck/epub.hpp"
#include "panduck/vocabulary.hpp"
#include "panduck_test.hpp"
#include "panduck_test_modules.hpp"

#include <chrono>
#include <cstddef>
#include <string>
#include <vector>

// epub's FIRST STANDALONE ASSERTIONS (#129). Until this file, every assertion about
// ReadEpub ran through SQL (test/sql/epub_reader.test), so through DuckDB.
//
// What is characteristic of EPUB is the SPINE: a book is several XHTML documents, and
// the reader walks them in spine order. test/fixtures/pandoc.epub is pandoc's output for
// a two-heading document, which pandoc splits into one section per chapter. So the
// assertions below are on the SECTIONS and their order, not only on a heading.

namespace panduck_test {

void RunEpubTests() {
	typedef ::panduck::DuckBlockVocabulary V;

	::panduck::ContainerStatus status;
	const std::vector<::panduck::Block> rows = ::panduck::epub::ReadEpub(FixturePath("pandoc.epub"), status);

	CHECK(status.Ok());
	// Measured through read_panduck_doc on 2026-11-10: 18 body rows and 6 metadata rows.
	CHECK_EQ(rows.size(), static_cast<size_t>(24));

	CheckVocabularyShape("epub", rows);

	// THE SPINE, in order: section, its heading, ..., a second section, its heading.
	size_t sections = 0;
	size_t first_section = rows.size();
	size_t second_section = rows.size();
	for (size_t i = 0; i < rows.size(); i++) {
		if (rows[i].element_type == V::TYPE_SECTION) {
			if (sections == 0) {
				first_section = i;
			} else if (sections == 1) {
				second_section = i;
			}
			sections++;
		}
	}
	CHECK_EQ(sections, static_cast<size_t>(2));
	CHECK_EQ(first_section, static_cast<size_t>(0));
	CHECK_EQ(second_section, static_cast<size_t>(10));
	if (second_section + 1 < rows.size()) {
		CHECK_EQ(Attr(rows[0], V::ATTR_ROLE), std::string("section"));
		CHECK_EQ(rows[1].element_type, Vocab(V::TYPE_HEADING));
		CHECK_EQ(Content(rows[1]), std::string("Heading One"));
		// A heading sits one level inside its section.
		CHECK_EQ(rows[1].level, rows[0].level + 1);
		CHECK_EQ(rows[second_section + 1].element_type, Vocab(V::TYPE_HEADING));
		CHECK_EQ(Content(rows[second_section + 1]), std::string("Heading Two"));
		CHECK_EQ(Attr(rows[second_section + 1], V::ATTR_HEADING_LEVEL), std::string("2"));
	}

	// Non-ASCII survives the container and the XML parser byte for byte.
	bool unicode = false;
	for (size_t i = 0; i < rows.size(); i++) {
		if (Content(rows[i]).find("caf\xC3\xA9 \xE2\x80\x94 em-dash") != std::string::npos) {
			unicode = true;
		}
	}
	CHECK_MSG(unicode, "the paragraph 'Unicode: cafe -- em-dash' lost its UTF-8");

	const ::panduck::Block *value = FindFirst(rows, V::KIND_VALUE, NULL);
	CHECK(value != NULL);
	if (value) {
		CHECK_EQ(Attr(*value, V::ATTR_KEY), std::string("date"));
	}

	// BOTH SIDES: a missing file is NOT_A_ZIP with no rows.
	::panduck::ContainerStatus missing;
	const std::vector<::panduck::Block> none = ::panduck::epub::ReadEpub(FixturePath("no_such_file.epub"), missing);
	CHECK(!missing.Ok());
	CHECK_EQ(static_cast<int>(missing.code), static_cast<int>(::panduck::ContainerStatus::NOT_A_ZIP));
	CHECK(none.empty());

	// A CHAPTER THAT IS NOT WELL-FORMED XML no longer fails the book. The fixture's
	// chapter 2 has HTML-isms a repair fixes (`<br>`, `&nbsp;`, a bare `&`, `<img>`
	// and `<hr>` with no slash); chapter 3 has an unclosed <p> no repair fixes, so it
	// is read as text. Both keep their words; chapter 1 is untouched.
	::panduck::ContainerStatus lenient;
	const std::vector<::panduck::Block> book =
	    ::panduck::epub::ReadEpub(FixturePath("malformed_chapters.epub"), lenient);
	CHECK(lenient.Ok());
	CheckVocabularyShape("epub (malformed chapters)", book);
	bool well_formed = false, repaired_heading = false, repaired_text = false, text_heading = false,
	     text_second = false, text_quotes = false;
	for (size_t i = 0; i < book.size(); i++) {
		const std::string c = Content(book[i]);
		well_formed = well_formed || c.find("The first chapter parses as XML.") != std::string::npos;
		repaired_heading = repaired_heading || (book[i].element_type == Vocab(V::TYPE_HEADING) && c == "HTML Isms");
		// &nbsp; is U+00A0 and &mdash; U+2014; the bare & reads as itself.
		repaired_text = repaired_text || c.find("two\xC2\xA0\xE2\x80\x94 Rc & Arc & friends.") != std::string::npos;
		text_heading = text_heading || c.find("Unclosed") != std::string::npos;
		text_second = text_second || c.find("Second paragraph survives.") != std::string::npos;
		text_quotes = text_quotes || c.find("Ownership rules \xE2\x80\x9Cstay\xE2\x80\x9D.") != std::string::npos;
	}
	CHECK_MSG(well_formed, "a malformed chapter must not cost the well-formed one its text");
	CHECK_MSG(repaired_heading, "a repaired chapter keeps its structure: 'HTML Isms' should still be a heading");
	CHECK_MSG(repaired_text, "a repaired chapter lost its text or its entities");
	CHECK_MSG(text_heading, "the unrepairable chapter lost its heading text");
	CHECK_MSG(text_second, "the unrepairable chapter lost its second paragraph");
	CHECK_MSG(text_quotes, "the unrepairable chapter did not decode &ldquo; and &rdquo;");

	// THE REPAIR IS LINEAR IN THE SIZE OF A BAD CHAPTER. epub_repair_linear.epub holds three
	// chapters of 400 to 600 KB, each unrepairable and each full of `<` that start no tag (see
	// test/fixtures/make_epub_repair_linear_epub.py). A repair that rescans the rest of the
	// chapter for every `<` needs minutes for the book (measured: 124 s on a build of
	// 77a671a); a linear one needs milliseconds. The bound is 10 s for all three,
	// far above a linear read and far below a quadratic one, so it does not pass by chance and
	// does not fail on a busy machine. The words are checked too: a repair that is fast and
	// drops text is no repair.
	::panduck::ContainerStatus linear;
	const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
	const std::vector<::panduck::Block> big =
	    ::panduck::epub::ReadEpub(FixturePath("epub_repair_linear.epub"), linear);
	const double seconds =
	    std::chrono::duration_cast<std::chrono::duration<double> >(std::chrono::steady_clock::now() - started)
	        .count();
	CHECK(linear.Ok());
	CHECK_MSG(seconds < 10.0, "reading three big malformed chapters took " + std::to_string(seconds) +
	                              " s: the chapter repair is not linear");
	bool big_first = false, big_stray = false, big_space = false, big_quote = false;
	for (size_t i = 0; i < big.size(); i++) {
		const std::string c = Content(big[i]);
		big_first = big_first || c.find("The first chapter parses as XML.") != std::string::npos;
		big_stray = big_stray || c.find("Stray") != std::string::npos;
		big_space = big_space || c.find("Space") != std::string::npos;
		big_quote = big_quote || c.find("Quote") != std::string::npos;
	}
	CHECK_MSG(big_first && big_stray && big_space && big_quote, "a big malformed chapter lost its heading text");
}

} // namespace panduck_test

#endif // PANDUCK_WITH_EPUB
