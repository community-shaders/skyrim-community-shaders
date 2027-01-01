#include "SceneRenderer/Extensions/ClassifyInputs.h"

namespace SceneRenderer::Extensions
{
	namespace
	{
		// The inputs a scene pass took at its start, set on each thread it evaluates on. Null means live.
		thread_local const ClassifyInputSet* snapshot = nullptr;
	}

	ClassifyInputSet SampleClassifyInputs()
	{
		if (snapshot)
			return *snapshot;
		ClassifyInputSet set;
		const auto& inputs = RegisteredClassifyInputs();
		for (std::size_t i = 0; i < inputs.size(); ++i)
			if (inputs[i] && inputs[i]())
				set.bits |= static_cast<std::uint8_t>(1u << i);
		return set;
	}

	bool ClassifyInputOn(Api::ClassifyInput a_input)
	{
		if (snapshot)
			return snapshot->On(a_input);
		const auto sample = RegisteredClassifyInputs()[static_cast<std::size_t>(a_input)];
		return sample && sample();
	}

	ClassifyInputsScope::ClassifyInputsScope(const ClassifyInputSet* a_inputs) :
		previous(snapshot)
	{
		snapshot = a_inputs;
	}

	ClassifyInputsScope::~ClassifyInputsScope() { snapshot = previous; }
}
