#pragma once

#include "RenderGraph/ComputeProgram.h"

/**
* @brief DCLF's fixed compute programs, declared at namespace scope. DrawcallLimitFix::SetupResources queues them all on the programs pool,
 * and CS's setup join builds them before the first frame, where a failed build is fatal. Later setups read them with Get().
*/
namespace SceneRenderer::SetupPrograms
{
	namespace Detail
	{
		struct Entry;
	}

	class Compute
	{
	public:
		Compute() = default;

		/**
		 * @brief a_desc runs at Queue, on the render thread, so it may read switches. a_wanted, when given, is asked there too: false leaves the
		 * program out of this session.
		 */
		Compute(std::string_view a_owner, std::function<ComputeProgram::Desc()> a_desc, bool (*a_wanted)() = nullptr);

		/** @brief Any thread. Fatal when it was not queued or is not built. */
		std::shared_ptr<const ComputeProgram> Get() const;

	private:
		std::shared_ptr<Detail::Entry> entry;
	};

	/** @brief Render thread, once, before CS's setup join. */
	void Queue();
}
