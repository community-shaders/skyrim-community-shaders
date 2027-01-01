#pragma once

#include "SceneRenderer/Api/CullInputs.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace org
{
	class Buffer;
	class RenderPassBuilder;
	class VersionedBuffer;
	namespace services
	{
		class NamedVersions;
	}
}

namespace SceneRenderer::Draws
{
	struct SceneBuffers;
}

namespace SceneRenderer::Api
{
	// What select gets on the render thread. It answers with one of Versioned, Buffer or Index, or leaves the slot unbound.
	class CullBindingSelect
	{
	public:
		const Draws::SceneBuffers& scene;
		std::uint32_t frame = 0;                                // a binding may alternate by frame
		const org::services::NamedVersions* adopted = nullptr;  // null at a declaration

		// From the feature's scene resources.
		void Versioned(const std::shared_ptr<org::VersionedBuffer>& a_buffer) { versioned = &a_buffer; }
		// Made at scene setup.
		void Buffer(const std::shared_ptr<org::Buffer>& a_buffer) { buffer = &a_buffer; }
		// A pooled buffer's SRV index for this frame. No pass declares it.
		void Index(std::uint32_t a_srv) { srv = a_srv; }
		// With Index, for a publication an upload fills each frame: the late-bound buffer readers declare in place of the backing, so a
		// reader on another queue can wait for the upload. Answer it at declarations too.
		void Published(const std::shared_ptr<org::VersionedBuffer>& a_buffer) { published = &a_buffer; }
		// With Versioned or Buffer: how many units readers may read now. 0 binds none. Unanswered means all of it.
		void Rows(std::uint32_t a_rows) { rows = a_rows; }

		// The answer.
		const std::shared_ptr<org::VersionedBuffer>* versioned = nullptr;
		const std::shared_ptr<org::Buffer>* buffer = nullptr;
		const std::shared_ptr<org::VersionedBuffer>* published = nullptr;
		std::uint32_t srv = 0;
		std::uint32_t rows = ~0u;
	};
}

namespace SceneRenderer::Extensions
{
	// Main thread, from a feature's early hooks: the main walk's hook is in, which InstallUpdateEntry requires.
	void NoteMainWalkInstalled();
	bool MainWalkInstalled();

	inline constexpr std::size_t kCullBindingSlots = static_cast<std::size_t>(Api::CullBindingSlot::Count);

	// Null without a binding.
	const Api::CullBinding* CullBindingOf(Api::CullBindingSlot a_slot);
	// Render thread, per pass or commit, never per object. a_adopted is null at a declaration.
	Api::CullBindingSelect SelectCullBinding(Api::CullBindingSlot a_slot, const Draws::SceneBuffers& a_scene, std::uint32_t a_frame = 0,
		const org::services::NamedVersions* a_adopted = nullptr);
	// The versioned answer, or a null handle. Stable while a_scene lives.
	const std::shared_ptr<org::VersionedBuffer>& CullBindingBuffer(Api::CullBindingSlot a_slot, const Draws::SceneBuffers& a_scene, std::uint32_t a_frame = 0);
	// The late-bound answer a reader declares, or a null handle. Stable while a_scene lives.
	const std::shared_ptr<org::VersionedBuffer>& CullBindingPublished(Api::CullBindingSlot a_slot, const Draws::SceneBuffers& a_scene);
	// Slots without a publication are skipped.
	void DeclareCullBindingPublications(org::RenderPassBuilder& a_builder, const Draws::SceneBuffers& a_scene, std::initializer_list<Api::CullBindingSlot> a_slots);
}
