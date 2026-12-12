#pragma once

#include <cstdint>

namespace DCLF::SceneCapture
{
	/** @brief What a captured object is (NodeRecord::kind). */
	enum NodeKind : std::uint16_t
	{
		kKindGeometry = 1u << 0,
		kKindNode = 1u << 1,
		kKindSwitch = 1u << 2,
		kKindBillboard = 1u << 3,
		kKindOrdered = 1u << 4,  // a BSOrderedNode itself. No engine class derives from it, and every reader of live nodes tests the exact class.
		kKindMultiBound = 1u << 5,
		kKindFadeNode = 1u << 6,
		kKindFaceGen = 1u << 7,
		kKindTree = 1u << 8,
		kKindCaptured = 1u << 9,   // a node capture contribution's exact RTTI, whose list is captured
		kKindLeafAnim = 1u << 10,  // a BSLeafAnimNode or a BSTreeNode (which derives from it): a node whose leaves the tree manager clocks
		// With kKindBillboard, the face mode (userFlags & 7, +0x128) in bits 13-15.
		kKindBillboardModeShift = 13,
	};
}
