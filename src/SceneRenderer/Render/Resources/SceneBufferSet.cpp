#include "RenderGraph/Async/Retirement.h"
#include "RenderGraph/Relocation/Holders.h"
#include "SceneRenderer/Gpu/PooledBackings.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Runtime/SceneGraph.h"

#include <ORGModuleServices/ElasticCapacity.h>

namespace SceneRenderer::Draws
{
	namespace
	{
		std::uint64_t DeviceAddressOf(const org::Buffer& a_buffer) { return PooledBackings::DeviceAddressOf(a_buffer); }

		/** @brief No caps, since the growth producer is its one acquirer. */
		std::shared_ptr<org::services::BackingPool> MakeGrowthPool()
		{
			auto hooks = PooledBackings::Hooks();
			return org::services::BackingPool::Create(std::move(hooks), ::RenderGraph::Frame::Retirement::Clock(), { .name = "cs.dclf.scene-buffers", .maxPerClass = 0 });
		}
	}

	SceneBufferSet& SceneBufferSet::Get()
	{
		static SceneBufferSet set;
		return set;
	}

	SceneBufferSet::SceneBufferSet() :
		set([this] {
			org::services::GrowableBufferSetHooks hooks;
			// On the preparation pool. A finished batch wakes the builder, which seals again.
			hooks.post = [](org::async::VersionGrowthWork a_work) { return Runtime::SceneGraph::Shared().PostGrowth(std::move(a_work)); };
			hooks.wake = [] { WakeSnapshotBuilder(); };
			hooks.uploads = [this] { return uploads.lock(); };
			hooks.addressOf = [](const org::Buffer& a_buffer) { return DeviceAddressOf(a_buffer); };
			hooks.pool = MakeGrowthPool();
			hooks.grown = [](const org::services::GrowableRegistration& a_buffer, std::uint64_t a_from, std::uint64_t a_to, std::uint64_t a_bytes) {
				logger::info("[DCLF] {}: {} {} to {} ({} KB), as graph work", a_buffer.name, a_from, a_to < a_from ? "shrunk" : "grown", a_to, a_bytes / 1024);
			};
			return hooks;
		}())
	{
		// After a move the next seal reads the addresses again, and frames wait for that set (AddressesCurrent).
		::RenderGraph::Relocation::AddBufferMovesListener([this] {
			const auto epoch = set.NoteBuffersMoved();
			logger::info(
				"[DCLF] buffers moved: the scene's buffer set reads its device addresses again at its next seal (move {}); "
				"frames wait for that set",
				epoch);
			WakeSnapshotBuilder();
		});
	}

	Versioned MakeVersioned(std::shared_ptr<org::Buffer> a_buffer, GrowableSpec a_spec)
	{
		return SceneBufferSet::Get().Make(std::move(a_buffer), std::move(a_spec));
	}

	void LetGo(org::services::NamedEntry& a_entry)
	{
		if (a_entry.lease)
			a_entry.lease.Bind(::RenderGraph::Frame::Retirement::SubmittedPoint());
		a_entry = {};
	}

	Versioned SceneBufferSet::Make(std::shared_ptr<org::Buffer> a_first, GrowableSpec a_spec)
	{
		org::services::GrowableBufferSpec spec{ .extent = a_spec.extent, .policy = a_spec.policy, .contents = a_spec.contents, .capture = std::move(a_spec.capture) };
		// Gives memory back once the scene asks for much less.
		spec.shrink = PooledBackings::Shrink();
		if (a_spec.shrink && spec.shrink.Shrinks())
			spec.shrink = *a_spec.shrink;
		// For the layouts and diagnostics. Shaders read the buffer view ref.
		spec.address = true;
		return set.Make(std::move(a_first), std::move(spec));
	}

	SealedSet SceneBufferSet::Seal(GrowthBuild&& a_build)
	{
		auto sealed = set.Seal(std::move(a_build));
		// The next seal that needs the growth posts it again.
		if (!sealed.error.empty() && failuresLogged++ < 8)
			logger::error("[DCLF] a growth of the scene's buffers failed: {}", sealed.error);
		return sealed;
	}
}
