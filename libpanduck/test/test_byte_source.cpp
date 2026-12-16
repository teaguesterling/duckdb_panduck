#include "panduck_test.hpp"

// WHAT IS ACTUALLY USED, rather than what might arrive transitively: size_t
// from <cstddef>, uint64_t from <cstdint>, memset from <cstring>, the fixture
// slurp's stream and iterator, std::string.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

// THE FIRST STANDALONE TEST WITH A DATA DEPENDENCY (issue #120, step 1).
//
// Every other file in this suite feeds a string literal to a reader. This one
// cannot: the claim under test is that an ARCHIVE can be opened from bytes
// rather than from a path, and a hand-built ZIP literal would prove the
// ByteSource plumbing against a toy rather than against the real containers
// docx and epub actually ship. So the fixture directory arrives from CMake as
// PANDUCK_TEST_FIXTURE_DIR and this file slurps the file itself.
//
// USING std::ifstream HERE IS NOT A LAYERING VIOLATION, and the distinction is
// worth stating because the whole point of ByteSource is to free the LIBRARY
// from the filesystem. A test is not the library: it is allowed to know where
// its data lives. What matters is that libpanduck/src/ no longer has to.
//
// THE IMPLICATION TO REMEMBER WHEN libpanduck IS EXTRACTED. The fixtures live
// at <repo>/test/fixtures/, OUTSIDE libpanduck/, because they are the
// extension's fixtures and duplicating a .docx to get a second copy byte-exact
// is exactly the trap the vendored vocabulary comment warns about. libpanduck
// is in-tree today so a relative path reaches them; the roadmap contemplates
// extracting it (docs/roadmap.md, L3), and on that day this compile definition
// points outside the project and has to be answered -- by vendoring a small
// fixture set, by a submodule, or by generating the archives at build time.
// Naming it now is cheaper than rediscovering it then.

// GUARDED INTERNALLY AS WELL AS IN CMake, which is this suite's convention: the
// file follows PANDUCK_HAVE_ZIP_CONTAINER in the source list, and the guard
// holds even if someone later adds it unconditionally. The container -- not
// docx or epub the READERS -- is what this exercises, so it is the container's
// availability that gates it; the fixtures are read as archives, never parsed
// as documents.
#ifdef PANDUCK_HAVE_ZIP_CONTAINER

#include "panduck/byte_source.hpp"
#include "panduck/zip_container.hpp"

#ifndef PANDUCK_TEST_FIXTURE_DIR
#error "PANDUCK_TEST_FIXTURE_DIR must be defined; libpanduck/CMakeLists.txt sets it"
#endif

namespace panduck_test {

namespace {

// FixturePath() and Slurp() are shared now (panduck_test.hpp), since #129 gave four more
// test files the same data dependency.

//! Reads one member through BOTH constructors and compares the bytes.
//!
//! BOTH SIDES ASSERTED, which is this project's standing rule: a check that
//! exercises only the side we expect to pass is half a check. If the new
//! ByteSource path returned nothing, a test that only asserted "no exception"
//! would pass; if the compatibility path regressed, a test that only exercised
//! the new one would not notice. So the expected LENGTH is pinned too -- a
//! measured constant, so that two readers agreeing on zero bytes cannot read as
//! success.
//!
//! `expected_size` was measured with
//!   python3 -c "import zipfile; print(len(zipfile.ZipFile(F).read(M)))"
void CheckMemberMatchesPath(const char *fixture, const char *member, size_t expected_size) {
	const std::string path = FixturePath(fixture);
	const std::string label = std::string(fixture) + ":" + member;

	// --- via the path constructor (the compatibility path) ---
	std::string from_path;
	{
		::panduck::ZipContainer zip(path);
		CHECK_MSG(zip.IsOpen(), label + " -- path constructor could not open the archive");
		CHECK_MSG(zip.Read(member, from_path), label + " -- path constructor could not read the member");
		CHECK_EQ(zip.Path(), path);
	}

	// --- via a MemorySource over the same file's bytes (the new path) ---
	const std::string bytes = Slurp(path);
	CHECK_MSG(!bytes.empty(), label + " -- fixture slurp came back empty; is PANDUCK_TEST_FIXTURE_DIR right?");
	std::string from_memory;
	{
		// `bytes` IS A NAMED LOCAL, not a temporary, because MemorySource refers
		// to the caller's buffer and never copies it (byte_source.hpp). It also
		// outlives `zip`, which keeps reading through the source on every
		// Read().
		::panduck::MemorySource source(bytes, label);
		::panduck::ZipContainer zip(source);
		CHECK_MSG(zip.IsOpen(), label + " -- MemorySource constructor could not open the archive");
		CHECK_MSG(zip.Read(member, from_memory), label + " -- MemorySource constructor could not read the member");
		// Path() falls back to the source's Name(), which is message material
		// and need not be openable.
		CHECK_EQ(zip.Path(), label);
	}

	CHECK_EQ(from_path.size(), expected_size);
	CHECK_EQ(from_memory.size(), expected_size);
	CHECK_MSG(from_memory == from_path, label + " -- the two constructors returned different bytes");
}

//! `Size()` AND `Name()` THROUGH A const REFERENCE, which is a COMPILE-TIME pin
//! masquerading as a runtime one: if either loses its `const`, this function
//! stops compiling. That is the property the const exists for -- a
//! `const ByteSource &` nobody can ask how big it is would be a wart every
//! implementation downstream inherits -- and it is cheaper to pin here than to
//! change the signature once steps 2 and 3 have implemented against it.
//!
//! `Read` is deliberately NOT exercised here: it is non-const on purpose,
//! because a file-backed source moves an OS file position to serve a read. See
//! the note on ByteSource::Size().
void CheckConstObservers(const ::panduck::ByteSource &source, uint64_t expected_size, const char *expected_name) {
	CHECK_EQ(source.Size(), expected_size);
	CHECK_EQ(source.Name(), std::string(expected_name));
}

void CheckMemorySourceMechanics() {
	const std::string bytes = "0123456789";
	::panduck::MemorySource source(bytes, "ten-digits");

	CHECK_EQ(source.Size(), static_cast<uint64_t>(10));
	CHECK_EQ(source.Name(), std::string("ten-digits"));
	CheckConstObservers(source, 10, "ten-digits");

	char buffer[16];
	memset(buffer, 0, sizeof(buffer));
	CHECK_EQ(source.Read(buffer, 4, 0), static_cast<size_t>(4));
	CHECK_EQ(std::string(buffer, 4), std::string("0123"));

	// POSITIONAL, with no cursor: the same source read twice at different
	// offsets must not depend on the order of the calls.
	memset(buffer, 0, sizeof(buffer));
	CHECK_EQ(source.Read(buffer, 3, 7), static_cast<size_t>(3));
	CHECK_EQ(std::string(buffer, 3), std::string("789"));
	memset(buffer, 0, sizeof(buffer));
	CHECK_EQ(source.Read(buffer, 3, 2), static_cast<size_t>(3));
	CHECK_EQ(std::string(buffer, 3), std::string("234"));

	// A SHORT READ IS A REPORT, NOT AN ERROR -- the rule the whole interface
	// hangs on. miniz probes past the end of a truncated archive looking for a
	// central directory, and that probe has to come back empty rather than loud.
	CHECK_EQ(source.Read(buffer, 8, 6), static_cast<size_t>(4));
	CHECK_EQ(source.Read(buffer, 4, 10), static_cast<size_t>(0));
	CHECK_EQ(source.Read(buffer, 4, 9999), static_cast<size_t>(0));
}

void CheckFileSourceMechanics() {
	const std::string path = FixturePath("pandoc.epub");
	::panduck::FileSource source(path);
	CHECK(source.IsOpen());
	CHECK_EQ(source.Name(), path);
	// Measured: `wc -c test/fixtures/pandoc.epub`.
	CHECK_EQ(source.Size(), static_cast<uint64_t>(5066));
	// Both implementations through the const reference, not just MemorySource:
	// FileSource is the one whose Size() could plausibly have wanted a lazy
	// stat, so it is the one worth proving does not.
	CheckConstObservers(source, 5066, path.c_str());

	// THE FIRST FOUR BYTES OF ANY ZIP are the local file header signature
	// "PK\x03\x04". Asserting them rather than just a non-zero count is what
	// makes this a read and not a syscall that returned something.
	char head[4];
	memset(head, 0, sizeof(head));
	CHECK_EQ(source.Read(head, 4, 0), static_cast<size_t>(4));
	CHECK_EQ(std::string(head, 4), std::string("PK\x03\x04", 4));

	// Reading at an offset must not need a preceding read, and the last two
	// bytes of this archive are inside its end-of-central-directory record.
	char tail[2];
	memset(tail, 0, sizeof(tail));
	CHECK_EQ(source.Read(tail, 2, 5064), static_cast<size_t>(2));
	CHECK_EQ(source.Read(tail, 2, 5066), static_cast<size_t>(0));

	// A MISSING FILE REPORTS, it does not throw -- the same bargain
	// ZipContainer::IsOpen() makes, and the reason FileSource has an IsOpen()
	// at all.
	::panduck::FileSource missing(FixturePath("there-is-no-such-fixture.zip"));
	CHECK(!missing.IsOpen());
	CHECK_EQ(missing.Size(), static_cast<uint64_t>(0));
	char ignored[4];
	CHECK_EQ(missing.Read(ignored, 4, 0), static_cast<size_t>(0));
}

void CheckNonArchiveReports() {
	// A ByteSource THAT IS NOT A ZIP must leave IsOpen() false rather than
	// throw, exactly as a non-ZIP path always has. Both arms pinned, so the new
	// constructor's failure behaviour is checked and not assumed.
	const std::string not_a_zip = "this is not an archive, it is a sentence";
	::panduck::MemorySource source(not_a_zip, "<not-a-zip>");
	::panduck::ZipContainer zip(source);
	CHECK(!zip.IsOpen());
	std::string out;
	CHECK(!zip.Read("word/document.xml", out));
	CHECK_EQ(zip.Path(), std::string("<not-a-zip>"));

	// An EMPTY source is the degenerate case the path constructor reaches for a
	// missing file, so it must report the same way.
	::panduck::MemorySource empty_source(std::string(), "<empty>");
	::panduck::ZipContainer empty_zip(empty_source);
	CHECK(!empty_zip.IsOpen());
}

//! A SOURCE THAT COUNTS ITS READS, because over httpfs every ByteSource::Read is
//! one ranged GET (src/reader_registry.cpp, FileHandleSource). The bytes are right
//! either way; the request count is what a remote reader pays for.
class CountingSource : public ::panduck::ByteSource {
public:
	explicit CountingSource(const std::string &bytes) : inner(bytes, "counting") {
	}
	uint64_t Size() const override {
		return inner.Size();
	}
	size_t Read(void *buffer, size_t nr_bytes, uint64_t offset) override {
		calls++;
		return inner.Read(buffer, nr_bytes, offset);
	}
	const std::string &Name() const override {
		return inner.Name();
	}
	size_t calls = 0;

private:
	::panduck::MemorySource inner;
};

//! THE ZIP LAYER MUST NOT TURN EVERY FIELD INTO A READ. minizip-ng reads headers a
//! few bytes at a time; passed straight through, opening constructs.docx and
//! reading three members took 352 ByteSource reads, 348 of them under 64 bytes
//! (measured 2026-11-12 on 605895c). miniz took 10. duckdb-excel hit the same thing
//! over httpfs (duckdb/duckdb-excel#114: 2,535 GETs for a 40 KB workbook).
//!
//! The bound is the intent, not a snapshot: a small archive costs a handful of
//! reads, the same order as miniz, never one per header field. 16 leaves room for
//! the block size to change without the test pinning it.
void CheckReadsAreBuffered() {
	const std::string bytes = Slurp(FixturePath("constructs.docx"));
	CountingSource source(bytes);
	{
		::panduck::ZipContainer zip(source);
		CHECK(zip.IsOpen());
		std::string document, styles, numbering;
		CHECK(zip.Read("word/document.xml", document));
		CHECK(zip.Read("word/styles.xml", styles));
		CHECK(zip.Read("word/numbering.xml", numbering));
		CHECK(!document.empty());
	}
	CHECK_MSG(source.calls <= 16, "constructs.docx: open + 3 members took " + std::to_string(source.calls) +
	                                  " ByteSource reads; over httpfs each is one GET");
}

//! A STORED ZIP BUILT IN MEMORY, so a test can have a directory of any size without a
//! binary fixture in the repository. Members are stored (method 0) with a real CRC,
//! because minizip-ng checks it when a member is closed. At most 65,535 members: the
//! end record here has no ZIP64 part.
uint32_t Crc32(const std::string &data) {
	uint32_t crc = 0xFFFFFFFFu;
	for (size_t i = 0; i < data.size(); i++) {
		crc ^= static_cast<unsigned char>(data[i]);
		for (int bit = 0; bit < 8; bit++) {
			crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
		}
	}
	return ~crc;
}

void PutLe(std::string &out, uint32_t value, int bytes) {
	for (int i = 0; i < bytes; i++) {
		out.push_back(static_cast<char>((value >> (8 * i)) & 0xFF));
	}
}

std::string BuildStoredZip(const std::vector<std::pair<std::string, std::string>> &members) {
	std::string body, directory;
	for (size_t i = 0; i < members.size(); i++) {
		const std::string &name = members[i].first;
		const std::string &data = members[i].second;
		const uint32_t crc = Crc32(data);
		const uint32_t offset = static_cast<uint32_t>(body.size());
		PutLe(body, 0x04034b50u, 4);
		PutLe(body, 20, 2);
		PutLe(body, 0, 2);
		PutLe(body, 0, 2); // stored
		PutLe(body, 0, 2);
		PutLe(body, 33, 2); // 1980-01-01
		PutLe(body, crc, 4);
		PutLe(body, static_cast<uint32_t>(data.size()), 4);
		PutLe(body, static_cast<uint32_t>(data.size()), 4);
		PutLe(body, static_cast<uint32_t>(name.size()), 2);
		PutLe(body, 0, 2);
		body += name;
		body += data;
		PutLe(directory, 0x02014b50u, 4);
		PutLe(directory, 20, 2);
		PutLe(directory, 20, 2);
		PutLe(directory, 0, 2);
		PutLe(directory, 0, 2); // stored
		PutLe(directory, 0, 2);
		PutLe(directory, 33, 2);
		PutLe(directory, crc, 4);
		PutLe(directory, static_cast<uint32_t>(data.size()), 4);
		PutLe(directory, static_cast<uint32_t>(data.size()), 4);
		PutLe(directory, static_cast<uint32_t>(name.size()), 2);
		PutLe(directory, 0, 2);
		PutLe(directory, 0, 2);
		PutLe(directory, 0, 2);
		PutLe(directory, 0, 2);
		PutLe(directory, 0, 4);
		PutLe(directory, offset, 4);
		directory += name;
	}
	std::string out = body;
	const uint32_t directory_start = static_cast<uint32_t>(out.size());
	out += directory;
	PutLe(out, 0x06054b50u, 4);
	PutLe(out, 0, 2);
	PutLe(out, 0, 2);
	PutLe(out, static_cast<uint32_t>(members.size()), 2);
	PutLe(out, static_cast<uint32_t>(members.size()), 2);
	PutLe(out, static_cast<uint32_t>(directory.size()), 4);
	PutLe(out, directory_start, 4);
	PutLe(out, 0, 2);
	return out;
}

//! A MEMBER IS FOUND BY NAME, and the rules for "by name" are minizip-ng's, which the
//! container's index must keep: case does not matter, `\` and `/` are the same
//! separator, and when two members have the same name the FIRST in the directory wins.
//! A name that is not there is absent, not an error. These checks pass with and
//! without the index; they pin what the index must not change.
void CheckLookupRules() {
	std::vector<std::pair<std::string, std::string>> members;
	members.push_back(std::make_pair(std::string("dir/Item.xml"), std::string("first")));
	members.push_back(std::make_pair(std::string("dir/item.XML"), std::string("second")));
	members.push_back(std::make_pair(std::string("back\\slash\\a.xml"), std::string("slashes")));
	members.push_back(std::make_pair(std::string("Plain.txt"), std::string("plain")));
	const std::string bytes = BuildStoredZip(members);
	::panduck::MemorySource source(bytes, "lookup-rules");
	::panduck::ZipContainer zip(source);
	CHECK(zip.IsOpen());
	std::string out;
	CHECK(zip.Read("DIR/ITEM.xml", out));
	CHECK_EQ(out, std::string("first"));
	CHECK(zip.Read("dir/item.xml", out));
	CHECK_EQ(out, std::string("first"));
	CHECK(zip.Read("back/slash/a.xml", out));
	CHECK_EQ(out, std::string("slashes"));
	CHECK(zip.Read("BACK\\SLASH\\A.XML", out));
	CHECK_EQ(out, std::string("slashes"));
	CHECK(zip.Read("plain.TXT", out));
	CHECK_EQ(out, std::string("plain"));
	// Same member twice in a row, and after a miss: the order of calls changes nothing.
	CHECK(!zip.Read("plain.tx", out));
	CHECK(!zip.Read("plain.txt2", out));
	CHECK(!zip.Read("lain.txt", out));
	CHECK(zip.Read("Plain.txt", out));
	CHECK_EQ(out, std::string("plain"));
	CHECK(zip.Read("Plain.txt", out));
	CHECK_EQ(out, std::string("plain"));
}

//! A READ MUST NOT WALK THE WHOLE DIRECTORY. An EPUB reads one member per chapter, and
//! minizip-ng finds a member by walking the central directory from the start, so a
//! book with C chapters and M members costs C x M header parses (profile in the
//! commit message). The count here is ByteSource reads, not time: the container reads
//! through a 1 MiB block, so a directory of 16 MiB costs about 16 block reads for every
//! walk and about two for a read by position. 65,000 members is the most one
//! end record can hold. Reading members at the END, 40 times, is the worst case for a walk.
//! The bound is the intent, not a snapshot: one walk to build the index, then a few
//! reads per member, never a walk each time.
void CheckLookupDoesNotWalkTheDirectory() {
	std::vector<std::pair<std::string, std::string>> members;
	for (int i = 0; i < 64996; i++) {
		char number[16];
		snprintf(number, sizeof(number), "%06d.txt", i);
		members.push_back(std::make_pair("pad/" + std::string(190, 'p') + number, std::string("x")));
	}
	// Four members at the end, read in turn: minizip-ng skips the walk when a read asks for
	// the member it is already on, so reading ONE member again and again hides the cost.
	for (int i = 0; i < 4; i++) {
		members.push_back(std::make_pair("tail/Last" + std::to_string(i) + ".xml", "last" + std::to_string(i)));
	}
	const std::string bytes = BuildStoredZip(members);
	CountingSource source(bytes);
	::panduck::ZipContainer zip(source);
	CHECK(zip.IsOpen());
	const size_t after_open = source.calls;
	const int reads = 40;
	for (int i = 0; i < reads; i++) {
		std::string out;
		CHECK(zip.Read(("tail/last" + std::to_string(i % 4) + ".xml").c_str(), out));
		CHECK_EQ(out, "last" + std::to_string(i % 4));
	}
	// A name that is not there is answered by the index: no read, no fallback walk.
	const size_t before_misses = source.calls;
	for (int i = 0; i < reads; i++) {
		std::string out;
		CHECK(!zip.Read(("tail/missing" + std::to_string(i) + ".xml").c_str(), out));
	}
	CHECK_EQ(source.calls, before_misses);
	const size_t used = before_misses - after_open;
	CHECK_MSG(used <= 200, std::to_string(reads) + " reads of members at the end of a 65,000-member archive took " +
	                           std::to_string(used) + " ByteSource reads; a walk per read costs about 16 each");
}

//! A TRUNCATED ARCHIVE THE LIBRARY CAN RECOVER MUST STILL GIVE UP ITS MEMBERS. With the end
//! record cut off, minizip-ng rebuilds the directory from the local headers, and its
//! mz_zip_goto_entry then refuses positions the rebuilt directory reaches (it keeps the
//! size of the directory it failed to read). The index holds those positions, so a
//! read by position lost members that minizip-ng's own name lookup finds. An
//! interrupted EPUB or docx download is this case. The last member of three is the
//! one that fails. (A different fault is older than the index and stays: in a recovered
//! archive some early members are not found by name, whatever the read order, before and
//! after the index change. The data is in the file; the container does not fix that.)
void CheckRecoveredArchiveReadsAllMembers() {
	std::vector<std::pair<std::string, std::string>> members;
	members.push_back(std::make_pair(std::string("one.xml"), std::string(300, '1')));
	members.push_back(std::make_pair(std::string("two.xml"), std::string(300, '2')));
	members.push_back(std::make_pair(std::string("three.xml"), std::string(300, '3')));
	const std::string whole = BuildStoredZip(members);
	// Cut inside the end record (22 bytes), and cut inside the central directory.
	const size_t directory_start = 3 * (30 + 300) + 7 + 7 + 9;
	const size_t cuts[] = {whole.size() - 22, directory_start + 100};
	for (size_t c = 0; c < sizeof(cuts) / sizeof(cuts[0]); c++) {
		const std::string bytes = whole.substr(0, cuts[c]);
		::panduck::MemorySource source(bytes, "truncated");
		::panduck::ZipContainer zip(source);
		const std::string label = "cut at " + std::to_string(cuts[c]);
		CHECK_MSG(zip.IsOpen(), label + " -- not opened");
		std::string out;
		CHECK_MSG(zip.Read("three.xml", out), label + " -- last member lost");
		CHECK_EQ(out, std::string(300, '3'));
	}
}

} // namespace

void RunByteSourceTests() {
	CheckMemorySourceMechanics();
	CheckFileSourceMechanics();
	CheckNonArchiveReports();

	// DOCX: the single-member case. word/document.xml is the part every docx
	// fixes by name, and the one src/docx_reader.cpp treats as required.
	CheckMemberMatchesPath("constructs.docx", "word/document.xml", 8503);

	// EPUB: the MULTI-MEMBER case, and the reason the container is deliberately
	// kept open across reads rather than reopened per member. An EPUB fixes only
	// META-INF/container.xml; the .opf and then each spine document are found by
	// following it, so three reads here go through the same still-live
	// MemorySource -- which is the property a per-read reopen would hide.
	CheckMemberMatchesPath("pandoc.epub", "META-INF/container.xml", 252);
	CheckMemberMatchesPath("pandoc.epub", "EPUB/content.opf", 1268);
	CheckMemberMatchesPath("pandoc.epub", "EPUB/text/ch001.xhtml", 817);

	// THREE MEMBERS FROM ONE OPEN CONTAINER, which the per-member helper above
	// does not cover: it opens a fresh container each time. This is the shape
	// epub.cpp actually uses.
	{
		const std::string bytes = Slurp(FixturePath("pandoc.epub"));
		::panduck::MemorySource source(bytes, "pandoc.epub");
		::panduck::ZipContainer zip(source);
		CHECK(zip.IsOpen());
		std::string container_xml, opf, chapter;
		CHECK(zip.Read("META-INF/container.xml", container_xml));
		CHECK(zip.Read("EPUB/content.opf", opf));
		CHECK(zip.Read("EPUB/text/ch001.xhtml", chapter));
		CHECK_EQ(container_xml.size(), static_cast<size_t>(252));
		CHECK_EQ(opf.size(), static_cast<size_t>(1268));
		CHECK_EQ(chapter.size(), static_cast<size_t>(817));
		// A member that is not there is absent, not fatal: the same report an
		// optional part gets.
		std::string absent;
		CHECK(!zip.Read("EPUB/text/there-is-no-ch999.xhtml", absent));
	}

	CheckReadsAreBuffered();
	CheckLookupRules();
	CheckLookupDoesNotWalkTheDirectory();
	CheckRecoveredArchiveReadsAllMembers();
}

} // namespace panduck_test

#endif // PANDUCK_HAVE_ZIP_CONTAINER
