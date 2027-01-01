#include "SceneRenderer/Render/Resources/Helpers.h"

#include "SceneRenderer/Extensions/CullInputs.h"

#include <Render/PassBuilders.h>
#include <Resources/Buffers/Buffer.h>
#include <Resources/Buffers/VersionedBuffer.h>

namespace SceneRenderer::Extensions
{
	namespace
	{
		// Written by a feature's early hooks, before InstallUpdateEntry reads it.
		bool mainWalkInstalled = false;

		const std::shared_ptr<org::VersionedBuffer> kNoCullBuffer;
		const std::shared_ptr<org::VersionedBuffer> kNoCullPublished;
	}

	void NoteMainWalkInstalled() { mainWalkInstalled = true; }
	bool MainWalkInstalled() { return mainWalkInstalled; }

	Api::CullBindingSelect SelectCullBinding(Api::CullBindingSlot a_slot, const Draws::SceneBuffers& a_scene, std::uint32_t a_frame,
		const org::services::NamedVersions* a_adopted)
	{
		Api::CullBindingSelect select{ a_scene, a_frame, a_adopted };
		if (const auto* entry = CullBindingOf(a_slot))
			entry->select(select);
		return select;
	}

	const std::shared_ptr<org::VersionedBuffer>& CullBindingBuffer(Api::CullBindingSlot a_slot, const Draws::SceneBuffers& a_scene, std::uint32_t a_frame)
	{
		const auto select = SelectCullBinding(a_slot, a_scene, a_frame);
		return select.versioned ? *select.versioned : kNoCullBuffer;
	}

	const std::shared_ptr<org::VersionedBuffer>& CullBindingPublished(Api::CullBindingSlot a_slot, const Draws::SceneBuffers& a_scene)
	{
		const auto select = SelectCullBinding(a_slot, a_scene);
		return select.published ? *select.published : kNoCullPublished;
	}

	void DeclareCullBindingPublications(org::RenderPassBuilder& a_builder, const Draws::SceneBuffers& a_scene, std::initializer_list<Api::CullBindingSlot> a_slots)
	{
		for (const auto slot : a_slots)
			if (const auto& published = CullBindingPublished(slot, a_scene))
				a_builder.ShaderResource(*published);
	}
}
