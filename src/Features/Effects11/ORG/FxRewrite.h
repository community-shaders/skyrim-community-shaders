#pragma once

// The ORG FX runtime's DXC rewrites: preset code that FXC compiles and DXC rejects, rewritten into equivalent code both accept.
// std only in this header; the implementation parses with tree-sitter's HLSL grammar (extern/tree-sitter-hlsl).
// Design: docs/development/org-fx-runtime.md, section 10.
//
// The rewrites work on preprocessed text without #line directives (what OrgFx::Parse reads), so they see code after macro
// expansion and do not depend on spacing or line endings. They never add or remove a line, so line numbers in Parse's and
// DXC's messages still match the preset text. Each one changes only code it fully understands; anything else is left as it
// is, with an Info diagnostic, and DXC's error then names the construct.
//
// 1. A class or struct declared inside a function whose static methods read the function's parameters or earlier locals
//    (NAT's MultiLUT_T: func_t::run reads color and dni). DXC: "reference to local variable declared in enclosing function".
//    The values a method reads become extra parameters of the method, and every Class::method(...) call in the function
//    passes them.
// 2. A local brace initializer of a struct that holds a texture or sampler (NAT's Texture2DAtlas r = {t, k};). DXC:
//    "initializer for type '...' unimplemented". It becomes a declaration and one assignment per member, on the same line.

#include "FxModel.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace OrgFx
{
	/** @brief The rewritten text, what was rewritten and what was left alone. */
	struct DxcRewrite
	{
		std::string text;
		std::uint32_t capturesRewritten = 0;      // local-class methods given their enclosing values as parameters
		std::uint32_t initializersRewritten = 0;  // brace initializers turned into member assignments
		std::vector<Diagnostic> diagnostics;      // Info: each rewrite and each construct left alone, with its line

		std::uint32_t Count() const { return capturesRewritten + initializersRewritten; }
	};

	/** @brief Rewrites a_text's FXC-only constructs (see above). Text that needs nothing comes back unchanged. */
	DxcRewrite RewriteForDxc(std::string_view a_text);
}
