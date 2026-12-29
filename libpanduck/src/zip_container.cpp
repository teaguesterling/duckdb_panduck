#include "panduck/zip_container.hpp"

// WHAT IS ACTUALLY USED, named here rather than arriving transitively: int32_t and
// int64_t from <cstdint>, std::unique_ptr from <memory> (also reached through the
// header, repeated because this file calls reset()), memcpy from <cstring>,
// std::vector from <vector>, std::unordered_map from <unordered_map>, tolower from <cctype>.
#include <cctype>
#include <cstdint>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

// minizip-ng, the zip library duckdb-excel uses. panduck used miniz until 2026-11-12;
// the two both define `mz_zip_writer_add_file`, so a static link holding panduck and
// excel failed with a duplicate symbol. vcpkg_ports/README.md says why the version is
// pinned to excel's. The `minizip-ng/` prefix is the include layout excel uses too.
#include "minizip-ng/mz.h"
#include "minizip-ng/mz_strm.h"
#include "minizip-ng/mz_zip.h"
#include "minizip-ng/mz_zip_rw.h"

namespace panduck {

namespace {

// A minizip-ng STREAM OVER A ByteSource. minizip-ng reads through a cursor
// (read/tell/seek); ByteSource is positional (byte_source.hpp). So this struct
// keeps the cursor that ByteSource deliberately does not have.
//
// THE `base` MEMBER COMES FIRST and is a plain `mz_stream`, because minizip-ng
// casts the `void *stream` it is given to `mz_stream *` to find the vtable.
//
// READS GO THROUGH ONE BLOCK BUFFER. minizip-ng reads a zip a few bytes at a time:
// each header field, each central-directory entry. Over httpfs every
// ByteSource::Read is one ranged GET, so passing those reads straight through cost
// 352 reads to open constructs.docx and read three members, against miniz's 10
// (measured 2026-11-12). duckdb-excel#114/#115 found and fixed the same thing.
// A read inside the block is a memcpy; a miss refills the block with ONE source
// read at the current position; a read at least a block long goes straight to the
// source, so a large member is never copied twice.
//
// 1 MiB, as excel's fix chose: most DOCX, ODT and EPUB files then cost one read to
// open, and the buffer is per open container, not per member.
//
// NOTHING HERE MAY THROW: a C frame sits between these callbacks and the caller.
// ByteSource::Read promises not to throw (byte_source.hpp); the block is allocated
// in ZipContainer::Open, before any callback runs, so the rest is arithmetic.
constexpr size_t kBlockSize = 1 << 20;

struct SourceStream {
	mz_stream base;
	ByteSource *source = nullptr;
	int64_t position = 0;
	std::vector<char> block;
	uint64_t block_start = 0;
	size_t block_len = 0;
};

SourceStream &Self(void *stream) {
	return *static_cast<SourceStream *>(stream);
}

// open and close are no-ops: the ByteSource is already open, and its owner closes it.
int32_t SourceOpen(void *, const char *, int32_t) {
	return MZ_OK;
}

int32_t SourceIsOpen(void *stream) {
	return Self(stream).source ? MZ_OK : MZ_STREAM_ERROR;
}

int32_t SourceRead(void *stream, void *buf, int32_t size) {
	auto &self = Self(stream);
	if (!self.source || size < 0) {
		return MZ_STREAM_ERROR;
	}
	char *out = static_cast<char *>(buf);
	size_t want = static_cast<size_t>(size);
	uint64_t pos = static_cast<uint64_t>(self.position);
	const uint64_t end = self.source->Size();
	size_t total = 0;
	while (want > 0 && pos < end) {
		if (pos >= self.block_start && pos < self.block_start + self.block_len) {
			size_t offset = static_cast<size_t>(pos - self.block_start);
			size_t n = self.block_len - offset;
			if (n > want) {
				n = want;
			}
			memcpy(out, self.block.data() + offset, n);
			out += n;
			want -= n;
			pos += n;
			total += n;
			continue;
		}
		if (want >= self.block.size()) {
			size_t got = self.source->Read(out, want, pos);
			if (got == 0) {
				break;
			}
			out += got;
			want -= got;
			pos += got;
			total += got;
			continue;
		}
		self.block_start = pos;
		self.block_len = self.source->Read(self.block.data(), self.block.size(), pos);
		if (self.block_len == 0) {
			break;
		}
	}
	self.position = static_cast<int64_t>(pos);
	return static_cast<int32_t>(total);
}

int32_t SourceWrite(void *, const void *, int32_t) {
	return MZ_STREAM_ERROR; // read-only
}

int64_t SourceTell(void *stream) {
	return Self(stream).position;
}

int32_t SourceSeek(void *stream, int64_t offset, int32_t origin) {
	auto &self = Self(stream);
	if (!self.source) {
		return MZ_STREAM_ERROR;
	}
	int64_t size = static_cast<int64_t>(self.source->Size());
	int64_t target;
	switch (origin) {
	case MZ_SEEK_SET:
		target = offset;
		break;
	case MZ_SEEK_CUR:
		target = self.position + offset;
		break;
	case MZ_SEEK_END:
		target = size + offset;
		break;
	default:
		return MZ_SEEK_ERROR;
	}
	// A seek outside the source is an error, not a clamp. minizip-ng seeks to find
	// the end-of-central-directory record, and a file too short to hold one must
	// fail the open rather than read from offset 0.
	if (target < 0 || target > size) {
		return MZ_SEEK_ERROR;
	}
	self.position = target;
	return MZ_OK;
}

int32_t SourceClose(void *) {
	return MZ_OK;
}

int32_t SourceError(void *) {
	return MZ_OK;
}

// create and destroy are never called: the stream lives inside Impl, and is passed
// to mz_zip_reader_open by address rather than made by mz_stream_create.
void *SourceCreate(void) {
	return nullptr;
}

void SourceDestroy(void **) {
}

mz_stream_vtbl source_stream_vtbl = {SourceOpen,  SourceIsOpen, SourceRead,   SourceWrite,   SourceTell, SourceSeek,
                                     SourceClose, SourceError,  SourceCreate, SourceDestroy, nullptr,    nullptr};

} // namespace

struct ZipContainer::Impl {
	SourceStream stream;
	void *reader = nullptr;
	bool open = false;

	// THE SOURCE THIS CONTAINER OWNS, which is only the path constructor's
	// FileSource. A container opened from a caller's ByteSource owns nothing:
	// lifetime belongs to whoever constructed the source (byte_source.hpp), and
	// the header says so where a caller will read it.
	std::unique_ptr<FileSource> owned_source;

	// MEMBER NAME -> POSITION OF ITS CENTRAL-DIRECTORY ENTRY, built once, on the first
	// Read. minizip-ng finds a member by walking the directory from the first entry
	// (mz_zip_locate_entry), so a read costs the member's position, and an EPUB that
	// reads one member per chapter costs chapters x members. See Read().
	std::unordered_map<std::string, int64_t> index;
	bool indexed = false;

	~Impl() {
		// ORDER MATTERS. Closing and deleting the reader stops any further call
		// into the stream; only then may the source it points at go away.
		// Releasing the reader here keeps that order explicit instead of resting
		// on member destruction order.
		if (reader) {
			mz_zip_reader_close(reader);
			mz_zip_reader_delete(&reader);
		}
		open = false;
	}
};

// `new` RATHER THAN make_uniq/make_unique: libpanduck is C++11
// (CMAKE_CXX_STANDARD 11), where std::make_unique does not exist yet, and
// make_uniq is DuckDB's.
ZipContainer::ZipContainer(const std::string &path_p) : impl(std::unique_ptr<Impl>(new Impl())), path(path_p) {
	// THE PATH CASE IS THE BYTE SOURCE CASE (issue #120): open a FileSource this
	// container owns and go through the same stream as every other source, so
	// there is one archive code path to keep correct rather than two. A missing
	// file, a directory, or a non-ZIP all leave IsOpen() false.
	impl->owned_source.reset(new FileSource(path));
	Open(*impl->owned_source);
}

ZipContainer::ZipContainer(ByteSource &source) : impl(std::unique_ptr<Impl>(new Impl())), path(source.Name()) {
	// `path` IS COPIED rather than referenced through the source, so Path()
	// keeps returning a stable `const std::string &` for both constructors and
	// a caller's error message does not depend on the source still being alive.
	Open(source);
}

void ZipContainer::Open(ByteSource &source) {
	impl->stream.base.vtbl = &source_stream_vtbl;
	impl->stream.base.base = nullptr;
	impl->stream.source = &source;
	impl->stream.position = 0;
	impl->stream.block_start = 0;
	impl->stream.block_len = 0;
	// The one allocation, made here so that no callback allocates. A failed
	// allocation leaves IsOpen() false rather than escaping the constructor.
	try {
		impl->stream.block.resize(kBlockSize);
	} catch (...) {
		return;
	}
	impl->reader = mz_zip_reader_create();
	if (!impl->reader) {
		return;
	}
	// A ZERO SIZE IS NOT SPECIAL-CASED: the reader rejects an archive too small to
	// hold a central directory, so a missing file (FileSource::Size() == 0) reports
	// exactly what a truncated one does -- IsOpen() false.
	if (mz_zip_reader_open(impl->reader, &impl->stream) == MZ_OK) {
		impl->open = true;
	}
}

ZipContainer::~ZipContainer() = default;

bool ZipContainer::IsOpen() const {
	return impl->open;
}

const std::string &ZipContainer::Path() const {
	return path;
}

namespace {

// THE KEY IS minizip-ng's MATCH RULE, written as a string. mz_zip_path_compare(a, b, 1)
// is 0 when the names are equal after tolower() on each byte, with '\\' and '/' counted
// as the same separator. Keeping that rule exactly is what keeps every reader's rows.
std::string IndexKey(const char *name) {
	std::string key(name);
	for (size_t i = 0; i < key.size(); i++) {
		key[i] = key[i] == '\\' ? '/' : static_cast<char>(tolower(static_cast<unsigned char>(key[i])));
	}
	return key;
}

// Fills `index` from one walk of the directory. The first entry of a name wins, as it
// does in minizip-ng's walk. A damaged entry ends the walk, as it ends the walk there:
// names before it are found, names after it are absent.
void BuildIndex(void *reader, std::unordered_map<std::string, int64_t> &index) {
	void *zip = nullptr;
	if (mz_zip_reader_get_zip_handle(reader, &zip) != MZ_OK) {
		return;
	}
	for (int32_t err = mz_zip_reader_goto_first_entry(reader); err == MZ_OK;
	     err = mz_zip_reader_goto_next_entry(reader)) {
		mz_zip_file *info = nullptr;
		if (mz_zip_reader_entry_get_info(reader, &info) != MZ_OK || !info || !info->filename) {
			break;
		}
		index.emplace(IndexKey(info->filename), mz_zip_get_entry(zip));
	}
}

} // namespace

bool ZipContainer::Read(const char *member, std::string &out) {
	return ReadMember(member, out, nullptr) == READ_OK;
}

namespace {

// minizip-ng's code as words a message can carry. A member whose declared size is
// wrong gives MZ_WRITE_ERROR (more data than declared, measured on epub_part_lying*.epub)
// or MZ_CRC_ERROR (a different length or content than declared).
std::string DescribeReadError(int32_t err) {
	switch (err) {
	case MZ_CRC_ERROR:
		return "checksum mismatch: the data does not match the size or CRC its header declares";
	case MZ_DATA_ERROR:
		return "corrupt compressed data";
	case MZ_WRITE_ERROR:
		// A listed size smaller than the data: the output buffer, sized from the header, fills first.
		return "the member holds more data than the size its header declares";
	case MZ_BUF_ERROR:
		return "the data does not fit the size its header declares";
	case MZ_SUPPORT_ERROR:
		return "unsupported compression or encryption";
	default:
		return "extraction failed (minizip-ng error " + std::to_string(err) + ")";
	}
}

} // namespace

ZipContainer::ReadResult ZipContainer::ReadMember(const char *member, std::string &out, std::string *cause) {
	// GUARD ON `open`: the constructor returns rather than throws, and a caller may
	// not have checked IsOpen().
	if (!impl->open) {
		return READ_MISSING;
	}
	if (!impl->indexed) {
		impl->indexed = true;
		BuildIndex(impl->reader, impl->index);
	}
	// CASE-INSENSITIVE, as miniz's mz_zip_reader_locate_file was with flags 0
	// (MZ_ZIP_FLAG_CASE_SENSITIVE unset). Keeping it means a member spelled
	// `Word/document.xml` by an odd writer still reads, exactly as before.
	std::unordered_map<std::string, int64_t>::const_iterator found = impl->index.find(IndexKey(member));
	if (found == impl->index.end()) {
		return READ_MISSING;
	}
	// FROM HERE THE MEMBER IS LISTED, so every failure is READ_FAILED.
	// GO TO THE ENTRY BY POSITION, which is what mz_zip_reader_locate_entry ends with
	// after its walk. The reader keeps a pointer to the zip's one file_info record, and
	// the zip refills that record in place when it moves. goto_first_entry makes the
	// reader hold the pointer (BuildIndex leaves it null after its last step); the zip
	// then moves to the member. This leans on minizip-ng 4.0.7 internals (the pinned
	// version, vcpkg_ports/minizip-ng); the fixtures of every zip format and the
	// recovered-archive test in test_byte_source.cpp would show a different behaviour.
	//
	// WHEN THE POSITION CANNOT BE TRUSTED, fall back to the library's own walk
	// (mz_zip_reader_locate_entry), which is what the container did before the index.
	// A truncated archive that minizip-ng recovers has a rebuilt directory, and
	// mz_zip_goto_entry refuses positions past the directory size it kept from the
	// failed first read; the walk makes no such check.
	void *zip = nullptr;
	if (mz_zip_reader_get_zip_handle(impl->reader, &zip) != MZ_OK ||
	    mz_zip_reader_goto_first_entry(impl->reader) != MZ_OK) {
		if (cause) {
			*cause = "the archive directory could not be walked";
		}
		return READ_FAILED;
	}
	if (mz_zip_goto_entry(zip, found->second) != MZ_OK) {
		if (mz_zip_reader_locate_entry(impl->reader, member, 1) != MZ_OK) {
			if (cause) {
				*cause = "the archive directory entry could not be reached";
			}
			return READ_FAILED;
		}
	}
	int32_t length = mz_zip_reader_entry_save_buffer_length(impl->reader);
	if (length < 0) {
		if (cause) {
			*cause = DescribeReadError(length);
		}
		return READ_FAILED;
	}
	std::string buffer(static_cast<size_t>(length), '\0');
	if (length > 0) {
		int32_t err = mz_zip_reader_entry_save_buffer(impl->reader, &buffer[0], length);
		if (err != MZ_OK) {
			if (cause) {
				*cause = DescribeReadError(err);
			}
			return READ_FAILED;
		}
	}
	out.swap(buffer);
	return READ_OK;
}

} // namespace panduck
