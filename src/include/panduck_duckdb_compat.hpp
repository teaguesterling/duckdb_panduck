#pragma once

#include "duckdb.hpp"
#include "duckdb/catalog/default/default_functions.hpp"
#include "duckdb/catalog/default/default_table_functions.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
// DuckDB main moved the definitions of GlobalTableFunctionState,
// TableFunctionBindInput and TableFunctionInput out of table_function.hpp, which
// now only forward-declares them. The header is absent on the v2.0.1 pin, where
// table_function.hpp still defines them, so the include must be conditional.
#if __has_include("duckdb/function/table_function_input.hpp")
#include "duckdb/function/table_function_input.hpp"
#endif

#include <string>
#include <type_traits>

namespace duckdb {
namespace panduck {

//! The type of a table function bind callback's `names` out-parameter, DERIVED
//! FROM DuckDB'S OWN TYPEDEF rather than written out.
//!
//! DuckDB v1.5.5 declares it `vector<string> &`; v2.0 changed it to
//! `vector<Identifier> &`, a case-insensitive wrapper. Naming either one
//! directly pins this extension to a single DuckDB major version -- and
//! `Identifier` does not exist in the older tree, so a
//! `#if`-on-version would need the symbol to be spelled in a branch the
//! preprocessor keeps but the compiler still parses.
//!
//! Reading the type off `table_function_bind_t` sidesteps both problems:
//! whatever DuckDB declares is what these functions accept, and a future change
//! to the parameter follows automatically instead of breaking 44 signatures
//! again.
//!
//! Column names are still written as STRING LITERALS at every call site, which
//! is what makes this safe in both directions: `Identifier(const char *)` is
//! implicit, while construction from a runtime `string` is explicit. A name
//! built at runtime would not compile against v2.0 and would need an explicit
//! conversion -- deliberately, because an Identifier carries case-insensitive
//! semantics a bare string does not.
template <typename T>
struct BindNamesTypeOf;

template <typename R, typename A, typename B, typename C, typename D>
struct BindNamesTypeOf<R (*)(A, B, C, D)> {
	using type = typename std::remove_reference<D>::type;
};

using BindNames = typename BindNamesTypeOf<table_function_bind_t>::type;

//! Set a function's NULL handling across the v1.5.5 / v2.0 boundary.
//!
//! v1.5.5 exposes `null_handling` as a public member; v2.0 moved it behind
//! `SetNullHandling()` as part of encapsulating the function properties.
//! Neither spelling compiles against the other version, and there is no version
//! macro worth branching on: the interesting question is not "which DuckDB is
//! this" but "does this type have the setter", which the compiler can answer
//! directly.
//!
//! Overload resolution does the version detection. The `int` overload is
//! preferred when it is viable at all, and it is viable only when
//! `SetNullHandling` exists; otherwise the `long` overload takes the member.
//! Passing a literal 0 makes the int form the better match, so no version check
//! is written down anywhere.
template <typename FUNC>
auto SetNullHandlingCompat(FUNC &fn, FunctionNullHandling value, int) -> decltype(fn.SetNullHandling(value), void()) {
	fn.SetNullHandling(value);
}

template <typename FUNC>
void SetNullHandlingCompat(FUNC &fn, FunctionNullHandling value, long) {
	fn.null_handling = value;
}

//! Call this rather than either spelling: `SetNullHandling(fn,
//! SPECIAL_HANDLING)`.
//!
//! AND THE GREP THAT FINDS A LINE THAT DID NOT is on the ASSIGNMENT, not the
//! setter:
//!
//!     grep -rnE '\.(null_handling|stability|varargs|bind|serialize) *=' src/
//!
//! Searching for `SetNullHandling` finds only code that is ALREADY converted,
//! which is exactly how this shim existed while one line still assigned the
//! member directly -- compiling clean against the v1.5.5 pin and breaking the
//! v2.0 canary. A compile break surfaces only the FIRST such line, so the grep
//! matters more than the error message. Run over panduck 2026-09-06: the only
//! hit is the guarded fallback below, which is the one place the raw assignment
//! belongs.
//!
//! `varargs` is the member that would genuinely need a branch like this one --
//! v1.5's SimpleFunction has a public field and no SetVarArgs. The others
//! (stability, return_type) already have setters on the v1.5 pin and need no
//! shim at all. If panduck ever needs more of these, duckdb_yaml's
//! src/include/duckdb_compat.hpp is the fleet's most complete set rather than a
//! reason to grow another one here.
//!
//! Class and grep documented in duckdb_markdown
//! docs/duckdb_v2_migration.md:495-535.
template <typename FUNC>
void SetNullHandling(FUNC &fn, FunctionNullHandling value) {
	SetNullHandlingCompat(fn, value, 0);
}

//! Declare an optional NAMED parameter across the v1.5.6 / v2.0 boundary.
//!
//! v1.5.6 declares them by writing into `SimpleNamedParameterFunction`'s
//! `named_parameters` map. v2.0 deleted that base class outright -- TableFunction
//! is now `BaseTableFunction, SimpleFunction`, neither of which carries the map --
//! and replaced it with a signature built from Python-style parameter kinds.
//!
//! WHY "**kwargs" RATHER THAN A KEYWORD-ONLY PARAMETER, which is the reading that
//! looks right and is not. v1.5's map means "a set of optional, type-checked names;
//! reject anything else", and `AddKeywordOnly(name, type)` is NOT that: a parameter
//! with no default is REQUIRED on v2.0 -- function_binder.cpp throws "Missing value
//! for parameter %s in function call to %s" -- so porting that way would make
//! `options :=` mandatory and break every existing caller. A typed "**kwargs" IS
//! that set, which is how upstream migrated this same construct in read_csv.cpp:
//! the bag is conventionally named "options" and each former map entry becomes one
//! `.Add(key, type)` inside it.
//!
//! Either kind would still reach the bind the same way -- function_binder.cpp
//! documents that "only keyword-only and **kwargs arguments are handed back in
//! named_parameters", so `input.named_parameters.find("options")` in
//! reader_registry.cpp keeps working, and caller syntax is unchanged.
//!
//! The probe is `GetSignature()`, a MEMBER, not a header -- see the class note on
//! SetNullHandling above for why a header probe flips on a backport. It does assume
//! GetSignature and WithTypedKwargs arrive together, which held when this was
//! written; a tree with one and not the other would fail loudly at the call below
//! rather than silently take the wrong branch.
template <typename FUNC>
auto AddNamedParameterCompat(FUNC &fn, const char *name, LogicalType type, int) -> decltype(fn.GetSignature(), void()) {
	// Captured by value: `configure` is stored as a std::function and may outlive
	// this call.
	auto declared = std::move(type);
	auto add = [name, declared](auto &options) {
		options.Add(name, declared);
	};
	auto &signature = fn.GetSignature();
	if (signature.GetTypedKwargs()) {
		// ExtendTypedKwargs throws if there is no bag yet, and a second
		// WithTypedKwargs would REPLACE the first -- so branching keeps this safe
		// to call more than once per function.
		signature.ExtendTypedKwargs(add);
	} else {
		signature.WithTypedKwargs("options", add);
	}
}

template <typename FUNC>
void AddNamedParameterCompat(FUNC &fn, const char *name, LogicalType type, long) {
	fn.named_parameters[name] = std::move(type);
}

//! Call this rather than either spelling: `AddNamedParameter(fn, "options", type)`.
//!
//! The grep that finds an unconverted line is the `named_parameters =` arm of the
//! assignment grep documented on SetNullHandling above.
template <typename FUNC>
void AddNamedParameter(FUNC &fn, const char *name, LogicalType type) {
	AddNamedParameterCompat(fn, name, std::move(type), 0);
}

//! A scalar macro in a form that does not depend on DuckDB's struct layout.
//!
//! v1.5.5's DefaultMacro is {schema, name, parameters[8], named_parameters[8],
//! macro}; v2.0 collapsed it to {schema, name, macro_definition}, folding the
//! parameter list into the definition string as "(a, b) AS body". The SHAPE
//! differs, so a table written for one cannot compile against the other -- and
//! the table is the part worth keeping single, since it holds the actual SQL.
struct PanduckMacro {
	const char *schema;
	const char *name;
	//! nullptr-terminated, at most 7 plus the terminator to fit DuckDB's fixed
	//! array.
	const char *parameters[8];
	//! Also nullptr-terminated. `doc_render` really uses one (`format :=
	//! 'auto'`), so this is not a field that could be dropped for being always
	//! empty.
	DefaultNamedParameter named_parameters[8];
	const char *macro;
};

template <class T, class = void>
struct HasMacroDefinition : std::false_type {};

template <class T>
struct HasMacroDefinition<T, decltype(void(std::declval<T &>().macro_definition))> : std::true_type {};

//! Fill in whichever body representation this DuckDB's DefaultMacro has.
//!
//! These are SFINAE overloads on a template parameter rather than `if
//! constexpr`: the struct is a concrete type, so BOTH branches of an `if
//! constexpr` would still have to parse, and each names a member the other
//! version does not declare. Overload resolution discards the non-viable one
//! before it is ever instantiated.
template <class M>
auto AssignMacroBody(M &out, const PanduckMacro &src, const std::string &storage, int)
    -> decltype(void(out.macro_definition)) {
	// v2.0: parameters live inside the definition string, built by the caller.
	out.macro_definition = storage.c_str();
}

template <class M>
void AssignMacroBody(M &out, const PanduckMacro &src, const std::string &storage, long) {
	// v1.5.5: a fixed parameter array beside the body. `out` was
	// value-initialised, so named_parameters is already the {nullptr, nullptr}
	// terminator these macros want.
	out.macro = src.macro;
	for (size_t i = 0; i < 8; i++) {
		out.parameters[i] = src.parameters[i];
		out.named_parameters[i] = src.named_parameters[i];
	}
}

//! Build DuckDB's DefaultMacro from the neutral form.
//!
//! `storage` must outlive the returned value on v2.0, which holds a pointer
//! INTO it; the caller keeps it alive across the CreateInternalMacroInfo call.
//! On v1.5.5 the parameter strings are copied into the fixed array and
//! `storage` is untouched.
inline DefaultMacro MakeDefaultMacro(const PanduckMacro &src, std::string &storage) {
	DefaultMacro out {};
	if (HasMacroDefinition<DefaultMacro>::value) {
		storage = "(";
		for (idx_t i = 0; src.parameters[i]; i++) {
			if (i) {
				storage += ", ";
			}
			storage += src.parameters[i];
		}
		for (idx_t i = 0; src.named_parameters[i].name; i++) {
			if (i || src.parameters[0]) {
				storage += ", ";
			}
			storage += src.named_parameters[i].name;
			storage += " := ";
			storage += src.named_parameters[i].default_value;
		}
		storage += ") AS ";
		storage += src.macro;
	}
	AssignMacroBody(out, src, storage, 0);
	out.schema = src.schema;
	out.name = src.name;
	return out;
}

//! The ClientContext of a scalar function's ExpressionState, across the v2.0.0 /
//! DuckDB main boundary (#173).
//!
//! v2.0.0's `ExpressionState::GetContext()` returns `ClientContext &`. DuckDB main
//! (duckdb/duckdb 7cda1961d02, 2026-11-06, "Use Context instead of ClientContext in
//! more expression code") changed it to return the new `duckdb::Context`, and added
//! `GetClientContext()` for the old meaning. A `Context` does not convert to a
//! `ClientContext &`, so every panduck call that passed `state.GetContext()` on to an
//! API taking a ClientContext stopped compiling.
//!
//! Same probe as SetNullHandling above: the `int` overload exists only where
//! `GetClientContext()` does, so no version is written down.
//!
//! THE GREP THAT FINDS AN UNCONVERTED LINE: `grep -rn '\.GetContext()' src/*.cpp`.
//! It should find nothing. A line that still compiles on main, because its callee
//! takes a `Context`, is still converted: one rule is easier to keep than a list of
//! the safe exceptions.
template <typename STATE>
auto ClientContextOfCompat(STATE &state, int) -> decltype(state.GetClientContext()) {
	return state.GetClientContext();
}

template <typename STATE>
ClientContext &ClientContextOfCompat(STATE &state, long) {
	return state.GetContext();
}

//! Call this rather than `state.GetContext()`: `ClientContextOf(state)`.
template <typename STATE>
ClientContext &ClientContextOf(STATE &state) {
	return ClientContextOfCompat(state, 0);
}

//! The RegisteredStateManager of a ClientContext, across the v2.0 / DuckDB main
//! boundary.
//!
//! v2.0 holds it in the public member `ClientContext::registered_state`. DuckDB
//! main (read at duckdb/duckdb 68f07121dea, 2026-12-04) moved it into the
//! client's `Context`, so it is `context.GetContext().GetRegisteredState()`
//! there, and the member is gone.
//!
//! Same probe as SetNullHandling above: the `int` overload exists only where
//! `ClientContext::GetContext()` returns something with `GetRegisteredState()`.
//!
//! THE GREP THAT FINDS AN UNCONVERTED LINE: `grep -rn 'registered_state' src/`.
//! It should find nothing outside this block.
template <typename CLIENT>
auto RegisteredStateOfCompat(CLIENT &context, int) -> decltype(context.GetContext().GetRegisteredState()) {
	return context.GetContext().GetRegisteredState();
}

template <typename CLIENT>
RegisteredStateManager &RegisteredStateOfCompat(CLIENT &context, long) {
	return *context.registered_state;
}

//! Call this rather than `context.registered_state`: `RegisteredStateOf(context)`.
template <typename CLIENT>
RegisteredStateManager &RegisteredStateOf(CLIENT &context) {
	return RegisteredStateOfCompat(context, 0);
}

} // namespace panduck
} // namespace duckdb
