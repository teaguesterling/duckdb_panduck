#pragma once

#include "duckdb.hpp"
#include "yyjson.hpp"
#include "duckdb/function/scalar_function.hpp"

namespace duckdb {

class PandocBlockConvert {
public:
	// Register all Pandoc block conversion functions
	static void Register(ExtensionLoader &loader);

	// Core conversion function (exposed for reuse)
	//! `note_blocks` is the panduck_note_blocks setting: when true a Note keeps its
	//! blocks as nested block rows (#140). False is the default and the v0.17.0 shape.
	static void ConvertPandocAstToBlocks(const string &json, vector<Value> &result, bool note_blocks = false);

	//! Level-parameterised block flattener, the block-side twin of
	//! PandocInlineConvert::ConvertPandocInlinesValToDbInlines. `base_level` is the level
	//! given to the blocks themselves (children of a container at level N are at N+1),
	//! `order` is the running element_order counter, and `depth` is the recursion budget
	//! shared with the caller. Called by the inline converter for a Note's body.
	static void ConvertPandocBlocksValToDbBlocks(duckdb_yyjson::yyjson_val *blocks_val, int32_t base_level,
	                                             int32_t &order, vector<Value> &result, idx_t depth);

	//! The inverse: duck_block rows -> a pandoc blocks array inside `doc`. The first row
	//! is a top-level block; deeper rows are its descendants.
	static duckdb_yyjson::yyjson_mut_val *ConvertDbBlocksToPandocVal(duckdb_yyjson::yyjson_mut_doc *doc,
	                                                                 const vector<Value> &rows, idx_t depth);

	//! The panduck_note_blocks setting for this query.
	static bool NoteBlocksSetting(ClientContext &context);

private:
	// pandoc_ast_to_blocks(json VARCHAR) -> LIST(duck_block)
	// Convert Pandoc JSON AST blocks to duck_block list
	static void PandocAstToBlocksFun(DataChunk &args, ExpressionState &state, Vector &result);

	// duck_blocks_to_pandoc_blocks(blocks LIST(duck_block)) -> VARCHAR
	// Convert duck_block list to Pandoc JSON blocks array
	static void DuckBlocksToPandocBlocksFun(DataChunk &args, ExpressionState &state, Vector &result);

	// read_pandoc_ast(file_path VARCHAR) -> LIST(duck_block)
	// Read a Pandoc JSON file and convert to duck_blocks
	static void ReadPandocAstFun(DataChunk &args, ExpressionState &state, Vector &result);

	// The canonical names taken over from duck_block_utils (converter handoff
	// step 4). A member so it can reach the private converters above.
	static void RegisterCanonicalNames(ExtensionLoader &loader);
};

} // namespace duckdb
