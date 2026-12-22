#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

/**
 * @brief Finds code in a SPIR-V module that a GPU driver is known to compile wrongly. It reads what DXC emits, so helpers, macros
 * and defines are already resolved.
 *
 * Equality guards. AMD's RDNA2 compiler on Windows mishandles a merge of this form, which is what DXC makes of `C || other`:
 *
 *     branch !C -> rest, merge             (C is `value == constant`: the branch tests `value != constant`)
 *     rest:  other = ...; branch merge
 *     merge: skip = phi(true from the first block, other from rest); branch skip -> exit, after
 *
 * In `after`, !C holds. The compiler assumes the opposite, C, and replaces the value with the constant there. It does the same with
 * the condition itself: `if (a >= n || other) return;` makes a later `a < n` false. Only the first test of an `||` is affected, and
 * only when the branch tests the negated form. The same tests as an `&&`, joined by a bitwise or, or behind an explicit OpLogicalNot
 * came out right on that driver. Those are Level::Related: the same idea in a form not seen to fail.
 *
 * Stores through per-lane descriptors. AMD's GCN compiler on Vulkan turns one in a fragment stage into a loop over the lanes'
 * descriptors that never ends when its first lane is a helper lane.
 *
 * docs/development/shader-rules.md has the rules and the rewrites.
 */
namespace ShaderCheck
{
	enum class Hazard : std::uint8_t
	{
		EqualityGuard,
		NonUniformStore,
	};

	enum class Level : std::uint8_t
	{
		/** A form that fails, or the GCN store with early depth tests. */
		Error,
		/** The GCN store without early depth tests: helper lanes are rarer there, not absent. */
		Warning,
		/** A form near a failing one that compiled correctly where it was tried. */
		Related,
	};

	struct Finding
	{
		Hazard hazard;
		Level level;
		std::string entryPoint;
		std::string stage;
		/** Where the guard's first test or the store is. Empty and 0 without debug info (DXC -Zi). */
		std::string file;
		std::uint32_t line = 0;
		/** Where the replaced value is used first, for an equality guard. */
		std::string useFile;
		std::uint32_t useLine = 0;
		std::string message;
		/**
		 * @brief The reason given in the source, when it allows the finding: `// shader-check: allow equality-guard: <reason>` on the
		 * finding's line or the line above. Read from Options::readSource or the text that -Zi embeds. A module without debug info
		 * names no line, so it allows nothing.
		 */
		std::string allowed;
	};

	struct Options
	{
		/** Also report Level::Related. */
		bool related = false;
		/**
		 * @brief The text of a source file the module's debug info names, to look for annotations in. It comes before the embedded
		 * text, whose lines are not the file's when the source was rewritten before the compile. Empty: only the embedded text.
		 */
		std::function<std::optional<std::string>(const std::string& a_path)> readSource;
	};

	/**
	 * @brief The module's findings, in code order.
	 * @param a_error Why the module could not be checked. Empty when it was.
	 */
	std::vector<Finding> Check(std::span<const std::uint32_t> a_spirv, const Options& a_options, std::string& a_error);

	/** @brief A finding's name in annotations and output: equality-guard or nonuniform-store. */
	std::string_view Name(Hazard a_hazard);
	std::string_view Name(Level a_level);
}
