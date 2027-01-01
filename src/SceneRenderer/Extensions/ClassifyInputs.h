#pragma once

#include "SceneRenderer/Api/ClassifyInputs.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace SceneRenderer::Extensions
{
	// Every input's value at once, one bit each.
	struct ClassifyInputSet
	{
		std::uint8_t bits = 0;

		bool On(Api::ClassifyInput a_input) const { return ((bits >> static_cast<unsigned>(a_input)) & 1u) != 0; }

		bool operator==(const ClassifyInputSet&) const = default;
	};
	inline constexpr std::size_t kClassifyInputs = static_cast<std::size_t>(Api::ClassifyInput::Count);
	static_assert(kClassifyInputs <= sizeof(ClassifyInputSet::bits) * 8);

	// By input. Null without its feature.
	using ClassifyInputSamplers = std::array<bool (*)(), kClassifyInputs>;
	const ClassifyInputSamplers& RegisteredClassifyInputs();

	// Any thread. From the thread's snapshot if a ClassifyInputsScope is installed, otherwise live.
	ClassifyInputSet SampleClassifyInputs();
	// Any thread. As SampleClassifyInputs takes it.
	bool ClassifyInputOn(Api::ClassifyInput a_input);

	// Installs a_inputs on this thread while it lives, so a scene pass's pool work keeps one answer even if the menu switches a feature.
	class ClassifyInputsScope
	{
	public:
		explicit ClassifyInputsScope(const ClassifyInputSet* a_inputs);
		~ClassifyInputsScope();
		ClassifyInputsScope(const ClassifyInputsScope&) = delete;
		ClassifyInputsScope& operator=(const ClassifyInputsScope&) = delete;

	private:
		const ClassifyInputSet* previous;
	};
}
