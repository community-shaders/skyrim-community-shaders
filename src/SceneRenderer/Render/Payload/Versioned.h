#pragma once

// Features include this header directly, so it must stay self-contained.

#include <ORGModuleServices/ElasticCapacity.h>
#include <ORGModuleServices/GrowableBufferSet.h>
#include <ORGModuleServices/GrowableBufferTypes.h>
#include <ORGModuleServices/GrowthPolicy.h>
#include <Resources/Buffers/Buffer.h>
#include <Resources/Buffers/VersionedBuffer.h>

#include <cstdint>
#include <memory>
#include <optional>

namespace SceneRenderer::Draws
{
	/** @brief A buffer that grows by publishing new versions, so nothing waits for work recorded against the old ones. */
	using Versioned = std::shared_ptr<org::VersionedBuffer>;
	/** @brief The only source of a versioned buffer's address, SRV index and capacity. `sealed` is the producer's set, `adopted` the frame's. */
	using NamedVersions = org::services::NamedVersions;

	struct GrowableSpec
	{
		org::services::BufferExtent extent;
		org::services::GrowthPolicy policy = org::services::GrowthPolicy::Doubling();
		org::services::GrowableContents contents = org::services::GrowableContents::Fresh;
		org::services::GrowableCapture capture;
		// Without one the buffer has the scene's rule (PooledBackings::Shrink).
		std::optional<org::services::ShrinkPolicy> shrink;
	};

	/** @brief Any thread. Creates the first version and registers it with the scene's set. */
	Versioned MakeVersioned(std::shared_ptr<org::Buffer> a_buffer, GrowableSpec a_spec);

	/** @brief Render thread. Lets a version held past its adoption go. Its backing is not reused before the submitted renders retire. */
	void LetGo(org::services::NamedEntry& a_entry);

	/** @brief 0 when the set predates the buffer. */
	inline std::uint64_t NamedUnits(const NamedVersions& a_sealed, const Versioned& a_buffer) { return a_sealed.UnitsOf(a_buffer); }

	inline const std::shared_ptr<org::Buffer>& Target(const std::shared_ptr<org::Buffer>& a_buffer) { return a_buffer; }
	inline std::shared_ptr<org::Buffer> Target(const Versioned& a_buffer) { return a_buffer ? a_buffer->Get() : nullptr; }
}
