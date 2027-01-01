#pragma once

#include "SceneRenderer/Api/TableFamilies.h"

#include <cstdint>

namespace SceneRenderer
{
	struct FrameGlobals;
	namespace SceneCapture
	{
		struct NodeRecord;
	}
}

namespace SceneRenderer::Api
{
	class RootListView;

	struct RootTests
	{
		float distance = 0.0f;  // fade-out distance from the root's centre, 0 for none
		bool height = false;
	};

	// The fade roots' OnVisible state, which decides whether and how faded the objects under them draw. Features/Fades lists the roots in a
	// table family, steps their states on the GPU and defines these functions.

	TableFamilyId RootStatesFamily();
	/** @brief Any thread holding the tables, never per object. Fills rows, nodes and index from the family's columns. */
	void ViewRootStates(const void* a_columns, RootListView& a_out);
	/** @brief Per join, never per frame. a_node is the fade node's mirror record. */
	RootTests TestRoot(const SceneCapture::NodeRecord& a_node);
	/** @brief Mixes what TestRoot reads of the globals into a 32-bit FNV-1a witness. A change rebinds every object. */
	void MixRootGlobals(const FrameGlobals& a_globals, std::uint32_t& a_witness);
	/** @brief Render thread, once per frame. Starts the write-back task, which is never joined per frame. */
	void KickRootWriteBack();
	/** @brief Render thread, at the depth commit. */
	void LatchRootGlobals(float (&a_eye)[4], float (&a_treeHeight)[2]);
}
