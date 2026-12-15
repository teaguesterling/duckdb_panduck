PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

# Configuration of extension
EXT_NAME=panduck
EXT_CONFIG=${PROJ_DIR}extension_config.cmake

# Include the Makefile from extension-ci-tools
include extension-ci-tools/makefiles/duckdb_extension.Makefile

# THE FORMAT GATE DOES NOT COVER libpanduck/, AND CANNOT BE MADE TO FROM HERE.
#
# extension-ci-tools' `format-check` runs
#   python3 duckdb/scripts/format.py --all --check --directories src test
# so `make format-check` returns 0 no matter what libpanduck/ looks like -- and had
# done since the first file moved behind the seam (issue #104, L2). Two files had
# quietly accumulated over-120-column lines from their `DuckBlockTypes::` ->
# `DuckBlockVocabulary::` renames, which is exactly what a format gate exists to
# catch.
#
# NOT fixed by editing that makefile: extension-ci-tools/ is VENDORED. A local edit
# there drifts silently from upstream and resurfaces as a mystery on the next sync.
# These targets live here instead, where they are panduck's own, and `--directories`
# takes a list so the upstream invocation is mirrored rather than reimplemented.
#
# Deliberately a SEPARATE target rather than a `format-check:` override: redefining a
# target an included makefile already defines is a warning-and-last-one-wins game, and
# which one wins depends on include order. An explicit name cannot be ambiguous. The
# cost is that it must be invoked explicitly -- so `check` below and the
# libpanduck-seam CI job both call it.
#
# NOTE format.py also runs cmake-format over CMakeLists.txt (.txt is in its extension
# map), so this gate covers libpanduck/CMakeLists.txt too and needs cmake-format on
# PATH -- `pip install cmake-format`.
# The seam scan had no make target at all -- CI invoked the script directly, so a
# local `make check` never ran it. Added here for the same reason as the format gate:
# a guard that only exists in CI is a guard you find out about after pushing.
.PHONY: check-libpanduck-seam
check-libpanduck-seam:
	python3 scripts/check_libpanduck_seam.py

.PHONY: format-check-libpanduck
format-check-libpanduck:
	python3 duckdb/scripts/format.py --all --check --directories libpanduck

.PHONY: format-fix-libpanduck
format-fix-libpanduck:
	python3 duckdb/scripts/format.py --all --fix --noconfirm --directories libpanduck
# Run every independent guard and report ALL of them, then fail if any failed.
#
# WRITTEN THIS WAY DELIBERATELY. A recipe of sequential lines stops at the first non-zero
# exit, so a red run silently skips whatever came after it and reads as an ordinary failure
# rather than "and three things went unverified". duck_block_utils shipped exactly that and
# measured it: 2 of 8 checks executing on a failure. These four are independent -- nothing
# justifies sequencing them -- so each runs, each reports, and the target fails at the end.
#
# The same hazard bit this repo one level down and cost more: sqllogictest aborts a .test
# file at the first failed assertion, so a real runaway defect sat behind an earlier
# failure and the test that existed for it never ran. THAT one cannot be fixed from here --
# when the suite is red, treat the assertion count as a floor, not a total.
.PHONY: check
check:
	@rc=0; \
	for c in check-vocabulary check-conformance check-converter check-divergence check-writeback check-wordloss check-converter-wordloss check-body-parity check-lambda-syntax check-test-skips check-libpanduck-seam format-check-libpanduck test_pandoc_alignment test_roundtrip; do \
	  printf '\n=== %s ===\n' "$$c"; \
	  $(MAKE) --no-print-directory $$c || rc=1; \
	done; \
	printf '\n'; \
	if [ $$rc -ne 0 ]; then echo "FAILED: one or more checks above"; else echo "All checks passed."; fi; \
	exit $$rc

# WHICH TEST FILES ARE BEING SKIPPED, and why. sqllogictest reports skips as a count by
# reason -- "skip on error_message matching 'HTTP': 5" -- and never says which files. On a
# clean extension directory, which is what every CI runner has, that is 5 whole files and
# 238 assertions gone under a summary reading "All tests passed" (#34, #59).
#
# A skip is legitimate when it is DECLARED with a reason, in the script's allowlist of
# (file, reason) pairs. An undeclared skip fails. Pass --list to report without gating.
#
# It runs each file separately, so it costs a full suite run; it is in `make check` rather
# than in `make test` for that reason.
.PHONY: check-test-skips
check-test-skips:
	python3 scripts/check_test_skips.py

# The same question as a CI runner sees it: an empty HOME has no community extensions, so
# the HTTP-matched skips actually happen. This is the one that catches a file going quiet.
.PHONY: check-test-skips-clean
check-test-skips-clean:
	HOME=$$(mktemp -d) python3 scripts/check_test_skips.py

# Check the vendored duck_block vocabulary against duck_block_utils' latest RELEASE (not
# main), by NAME AND VALUE, and check the copy's provenance stamp. Since spec 1.4 a copy
# BEHIND a release on minor passes: re-vendor only on a spec major change, or when panduck
# needs something a later minor added. A
# vendored copy and a submodule pin are both copies, and neither notices when upstream
# moves; more importantly, the C++ constants catch a rename but NOT a changed value,
# which compiles clean and silently stops matching. Skips cleanly (exit 0) when upstream
# is unreachable; pass --strict to make that a failure instead.
.PHONY: check-vocabulary
check-vocabulary:
	python3 scripts/check_duck_block_vocabulary.py

# The CONVERTER'S regression net, moved here ahead of the converter itself.
#
# duck_block_utils' rule for this relocation is FIX BEFORE MOVING: relocating buggy code
# relocates the bugs, so the net is green HERE first and the code moves under it. A
# regression after the move is then unambiguously caused by the move.
#
# During the handoff it runs against the converter still living upstream, loaded into
# panduck's binary. Once the converter is linked in locally, drop --load and the same
# assertions run unchanged -- which is the point: the net does not know which side of the
# move it is on.
.PHONY: check-converter
# THE REFERENCE IS OVERRIDABLE, because the default is a sibling's WORKING TREE and a
# working tree moves for reasons that have nothing to do with panduck. The default is still
# the local build -- it is the only one that catches divergence early -- but the gate now
# NAMES what it loaded and refuses to convict panduck on an unmerged branch. Point it at a
# known build to get a verdict that means something:
#     PANDUCK_CONVERTER_EXT=~/.duckdb/extensions/<ver>/<plat>/duck_block_utils.duckdb_extension \
#       make check-converter
PANDUCK_CONVERTER_EXT ?= $(realpath ../duckdb_duck_block_utils)/build/release/extension/duck_block_utils/duck_block_utils.duckdb_extension
check-converter:
	python3 test/converter/check_roundtrip_sweep.py --load "$(PANDUCK_CONVERTER_EXT)"

# Check every reader's output against duck_block_utils' pure-SQL conformance macros.
# Until this target existed, panduck's test suite checked panduck's own behaviour and
# NOTHING about duck_block conformance -- every such claim came from loading
# duck_block_utils by hand, once, interactively.
#
# The macros are READ FROM the upstream checkout, not copied into this tree: upstream
# already compares them against its own extension, and a copy here would be a third
# party to that agreement, checked by nobody. Skips cleanly (exit 0) when the checkout
# is absent; --strict makes that a failure. Override with:
#     python3 scripts/check_duck_block_conformance.py --upstream <path>
#
# They are pure SQL, which matters because panduck's duckdb submodule tracks the BRANCH
# v2.0-cyanoptera rather than a tag. It sits on the v2.0.0 release commit today, so the
# real validator loads; one `git submodule update --remote` moves it off-release and the
# validator becomes unloadable by any route, while these keep working.
#
# The script self-tests against five constructed documents FIRST and fails if the
# defects are not caught or the conforming control is rejected -- a check that cannot
# fire reports the same clean output as one that can.
.PHONY: check-conformance
check-conformance:
	python3 scripts/check_duck_block_conformance.py

# COMPARE panduck's copy of the converter against duck_block_utils' copy. The same file
# lives in both repos until handoff step 4 deletes theirs, and each repo tests its own copy
# against its own expectations -- which is NOT the same as the copies agreeing.
#
# That gap is not hypothetical: a hand-run version of this found a recursion bound panduck
# had lost, where a nested AST segfaulted here and raised a clean error upstream. Neither
# suite could see it, because the defect existed only in the relationship.
#
# It reports a SIGNAL TO INVESTIGATE, not a diagnosis, and it EXPIRES when step 4 removes
# the second copy. Skips cleanly when upstream is unreachable; --require makes that a
# failure.
.PHONY: check-divergence
check-wordloss:
	python3 scripts/check_word_loss.py

# The WRITE direction of the same audit: a pandoc AST round-tripped through panduck's
# converter must come back with every word it went in with. check-wordloss above compares
# READERS against pandoc and never exercises export; check-writeback asserts only that
# pandoc ACCEPTS the output, which an empty `Caption []` does. Fails, never skips, when
# pandoc or the build is missing.
.PHONY: check-converter-wordloss
check-converter-wordloss:
	python3 test/converter/check_converter_wordloss.py

# No SQL string in src/ may use DuckDB's single-arrow lambda `x -> ...` (#65): 1.5.5 prints a
# deprecation warning on stdout for it, and 2.0 rejects it by default. A STATIC scan, because
# the expand macro's lambdas cannot be bound -- and so never checked -- without markdown.
check-lambda-syntax:
	python3 scripts/check_lambda_syntax.py

check-divergence:
	python3 scripts/check_converter_divergence.py

# THE WRITE DIRECTION: every fixture's blocks must come back out as pandoc JSON that a
# REAL pandoc accepts. panduck's readers are deliberately more faithful than pandoc in
# places, and this is the check that keeps "more faithful" from becoming "incompatible":
# diverge freely, discard nothing, but the mapping back must stay total.
#
# It needs a real pandoc because the defect class is invisible from inside DuckDB. The
# first one it caught -- a Table holding duck_block's own {"headers":...,"rows":...}
# projection where pandoc's grammar demands a six-element array -- is well-formed JSON
# that every in-process assertion accepted and pandoc refused outright.
.PHONY: check-writeback
check-writeback:
	python3 scripts/check_pandoc_writeback.py

# Verify panduck's Pandoc AST mapping against a real pandoc binary. Skips cleanly (exit
# 0) when pandoc is not installed, so it is safe to chain onto other targets.
.PHONY: test_pandoc_alignment
test_pandoc_alignment:
	python3 test/pandoc/check_pandoc_alignment.py

# Differential validation: read each fixture with BOTH panduck and pandoc and compare
# at declared levels of equivalence. Requires a built extension (make release) as well
# as pandoc; skips cleanly when either is missing. Add --report to see raw divergences
# without asserting.
.PHONY: test_roundtrip
test_roundtrip:
	python3 test/roundtrip/check_roundtrip.py

# check-pdf -- the PDF read path, which the default suite cannot run.
#
# The `pdf` community extension statically links Poppler and Tesseract and declares
# excluded platforms (wasm x3, windows mingw/rtools/arm64), so an unconditional
# `INSTALL pdf` in the default suite would fail CI jobs that are otherwise green.
# test/sql/pdf_reader.test is therefore gated on PANDUCK_TEST_PDF and this target is what
# sets it. Until the file is wired into a platform-restricted CI job, this is the only
# place panduck's pdf path is exercised -- which is still a strict improvement on what
# preceded it, where nothing read a PDF at all.
# check-policy -- the reader-policy assertions that MUTATE the builtin registry.
#
# Proving that a re-registration cannot rename a source out of a denylist means actually
# re-registering a builtin extension, and Register() replaces the row in a PROCESS-WIDE
# registry every other test file in the unittest binary shares. Run inside the default suite
# it broke reader_registry.test three files later, and the original row cannot be restored
# through the public API. So it runs alone, here.
.PHONY: check-policy
check-policy:
	PANDUCK_TEST_POLICY_MUTATION=1 ./build/release/test/unittest "test/sql/reader_policy_mutation.test"

.PHONY: check-pdf
check-pdf:
	PANDUCK_TEST_PDF=1 ./build/release/test/unittest "test/sql/pdf_reader.test"
	PANDUCK_TEST_PDF=1 ./build/release/test/unittest "test/sql/doc_filename_pdf.test"

# PRE-PARSED FIXTURES AT THE pdf / markdown / webbed BOUNDARY.
#
# check-parsed-fixtures answers ONE question: would today's community extensions still
# produce the blocks stored in test/fixtures/parsed/? A failure is NOT a panduck bug -- it
# is notice that an upstream reader changed under panduck with no commit in this repo.
#
# It is NOT part of `check` and not part of the test suite, deliberately. It needs markdown,
# webbed and pdf installed, which is exactly what test/sql/parsed_fixtures.test is designed
# not to need. Keeping them apart is the point: the suite stays fast and dependency-free,
# and drift is reported as drift instead of as a mysterious assertion failure.
check-parsed-fixtures:
	python3 scripts/parsed_fixtures.py --check

# Regenerating PRINTS the structural diff it is about to bake in and writes it to
# parsed-fixture-drift.txt. Put that diff in the commit message. A red drift job that people
# regenerate without reading is worse than no job at all: it launders an upstream behaviour
# change into a green build under a commit saying "regenerate fixtures".
regen-parsed-fixtures:
	python3 scripts/parsed_fixtures.py --regen --diff-out parsed-fixture-drift.txt

# EXPANSION NEEDS THE markdown COMMUNITY EXTENSION, which a CI runner cannot download, so
# the assertions that actually parse an embedded fragment are env-gated. The DEFAULT-behaviour
# half -- that an unchanged call reads as it always did -- is NOT gated and runs everywhere.
#
# Worth knowing why the usual escape hatch does not apply: sqllogictest skips a test whose
# error matches 'HTTP', which is how other markdown-dependent files survive CI. panduck's gate
# raises a clearer message that matches nothing, so it fails hard instead. Gating deliberately
# is the honest version of what those files get by accident.
# panduck's native body walk (doc_section, doc_search_sections) against duck_blocks_body, spec
# 1.4 (#54): two encodings of one rule, compared. Needs a duck_block_utils >= 1.4 build; the
# test SKIPS without one. Defaults to the same sibling build check-converter uses.
PANDUCK_BODY_PARITY_EXT ?= $(PANDUCK_CONVERTER_EXT)
.PHONY: check-body-parity
check-body-parity:
	PANDUCK_BODY_PARITY_EXT="$(PANDUCK_BODY_PARITY_EXT)" ./build/release/test/unittest "test/sql/doc_body_parity.test"

check-expand:
	PANDUCK_TEST_EXPAND=1 ./build/release/test/unittest test/sql/expand_embedded_markdown.test
	PANDUCK_TEST_EXPAND=1 ./build/release/test/unittest test/sql/doc_filename_expand.test

.PHONY: test-require
# A TEST RUN THAT SKIPPED REPORTS SUCCESS. `require panduck` in a .test file means
# "skip unless available", so when the extension cannot be loaded EVERY file skips and
# the harness still prints "all tests passed" with exit 0. That is how 680 tests across
# this fleet went unrun behind 12 green registry checks in October 2026
# (duckdb/community-extensions#3086: the recorded extension version is truncated to 32
# bytes while the engine compares the untruncated value, so `require` finds nothing).
#
# `--require <name>` makes a MISSING require a hard failure instead -- see
# sqllogic_test_runner.cpp, where IsRequired(param) turns it into
# parser.Fail("require %s: FAILED"). It is SCOPED to the named requirement, so files
# gated on anything else (httpfs, notwindows, parquet) still skip normally. That scoping is why this
# is used rather than run_tests.py's --fail-require-skip, which collapses every skip
# reason into one string and so cannot tell an unloadable extension from a deliberate
# platform gate -- and which is a no-op as shipped anyway, searching stdout while the
# summary goes to stderr (duckdb/duckdb#27413, with a verified fix).
#
# THE NAME IS WRITTEN OUT, not $(EXT_NAME), because the two are not always the same:
# sitting_duck sets EXT_NAME=duckdb_ast while its tests say `require sitting_duck`, so
# $(EXT_NAME) there would match no token and make this guard a silent no-op -- the exact
# failure class it exists to catch.
#
# WATCHED IT FAIL BOTH WAYS on DuckDB 2.0 (b15358c371d) before being trusted, by moving
# the built extension aside (measured on duck_block_utils):
#     make test-require, present : exit 0  "2 skipped, 813 assertions in 16 cases"
#     make test-require, hidden  : exit 2  "require duck_block_utils: FAILED"
#     make test      , hidden    : exit 0  "ran tests: 0 passed, 18 skipped"  <-- the bug
# The present case's legitimate skips passing is the proof the scoping works.
#
# INERT ON THE v1.5.6 LINE, where `require` cannot fail: hiding the artifact changes
# nothing (measured on markdown and yaml). Harmless there, load-bearing on 2.0.
# Report the ASSERTION count this prints, never `make test`'s file count.
test-require:
	./build/release/test/unittest --require panduck "$(TESTS_BASE_DIRECTORY)*"
