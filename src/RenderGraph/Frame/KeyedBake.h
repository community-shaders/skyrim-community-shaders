#pragma once

#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/OneShot.h"
#include "RenderGraph/FrameAnchors.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace RenderGraph::Frame
{
	/**
	* @brief A texture or buffer made from settings: made again when the key changes, or when an output got a version that no submitted
	* bake wrote. It stays due until the stage whose commit took it is submitted. Render owner.
	*
	* In the pass's commit: if (bake.Due(key...)) { write the key's constants; open the gates; bake.Take(); }
	*/
	template <class... Key>
	class KeyedBake
	{
	public:
		explicit KeyedBake(std::string a_name) :
			shot(std::move(a_name)) {}

		/** @brief At setup, for each output whose versions change (a resize). Take marks them all as written. */
		template <class Twin>
		void Output(const DeclaredTwin<Twin>& a_output)
		{
			outputs.push_back({ [a_output] { return Revision::Adopted().Written(a_output); },
				[a_output] {
					FrameAnchors::AfterSubmit([a_output, version = Revision::Adopted().Version(a_output)] { NoteWritten(a_output, version); });
				} });
		}

		bool Due(const Key&... a_key)
		{
			if (!wanted || *wanted != std::tie(a_key...)) {
				wanted.emplace(a_key...);
				shot.Request();
			}
			if (shot.Due())
				return true;
			for (const auto& output : outputs) {
				if (!output.written())
					return true;
			}
			return false;
		}

		/** @brief Inside a commit: this run makes what the last Due asked for. */
		void Take()
		{
			shot.Take();
			for (const auto& output : outputs)
				output.take();
		}

		/** @brief Makes it again with the same key, as for a new program. */
		void Restart() { wanted.reset(); }

	private:
		struct OutputCalls
		{
			std::function<bool()> written;
			std::function<void()> take;
		};

		OneShot shot;
		std::optional<std::tuple<Key...>> wanted;
		std::vector<OutputCalls> outputs;
	};
}
