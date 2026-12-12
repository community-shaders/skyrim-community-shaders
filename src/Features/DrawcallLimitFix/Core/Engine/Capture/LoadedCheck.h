#pragma once

// The check of captures taken when a loader thread finishes a reference's 3D (SWF_EVENT_3D_LOADED): each is compared with the capture the
// attach takes, and never used. Off without CS_DCLF_LOADED_CHECK.

#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneCapture.h"

#include <cstdint>
#include <memory>

namespace DCLF::LoadedCheck
{
	/**
	 * @brief What the check compares, field by field: the capture's records, the materials' bytes and texture views, and what the scene index
	 * reads at an attach beside them (bounds, fade type, shading inputs, portal gates, the owners' form IDs).
	 *
	 * Every write hook notes what it wrote on which object. A difference that a note covers is named by its hook. One that no note covers
	 * half a second later is an engine write below the root that no hook sees: logged, and fatal with CS_DCLF_MIRROR_STRICT. The wait is
	 * for a writer on another thread whose hook had not returned yet. Differences of the root itself are only counted, since an attach
	 * reads its root again.
	 *
	 * With 2 the check also edits one field of each kind of record inside the attach hook, with no hook told, looks whether it names the
	 * edit, and puts the value back.
	 */
	namespace Detail
	{
		inline bool on = false;
	}
	inline bool On() { return Detail::on; }

	/** @brief Before DCLF's first subscription. Reads the switch. */
	void Init();
	/** @brief Subscribes to the loaded event. Off, logged, with a SceneWriterFramework that has none. */
	void Install();

	/** @brief In the attach hook: SceneCapture::CaptureAttached, compared with the root's loaded capture when the check is on. */
	std::unique_ptr<SceneCapture::Records> CaptureAttached(const RE::NiAVObject& a_root, const RE::NiAVObject* a_parent);

	// What the write hooks wrote, noted on the writer's thread after the write. Call only when On.
	void NoteUpdate(const SceneCapture::Update& a_update);
	/** @brief A geometry's property or alpha was swapped, or its property's fade node. In the world or not. */
	void NoteLeaf(const RE::BSGeometry& a_geometry);
	void NoteChildEdit(const void* a_child, const void* a_parent);
	void NoteMaterial(const void* a_material);
	void NoteTexture(const void* a_texture);
	void NoteShading(const void* a_property);
	void NoteColour(const void* a_colour);
	void NoteBounds(const void* a_key);
}
