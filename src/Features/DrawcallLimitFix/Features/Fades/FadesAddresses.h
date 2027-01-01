#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"

#include <cstddef>
#include <cstdint>

namespace DCLF::Features::Fades::Address
{
	inline constexpr SceneRenderer::Engine::Offset kFadeStepDivisor{ { 390877 }, { 513153 } };   // float: the fade-in time
	inline constexpr SceneRenderer::Engine::Offset kFadeStepMax{ { 390885 }, { 513161 } };       // float: the largest fade step
	inline constexpr SceneRenderer::Engine::Offset kFadeFrameCounter{ { 390886 }, { 513162 } };  // std::int32_t: the fade code's frame counter
	inline constexpr SceneRenderer::Engine::Offset kFadeStepTime{ { 390954 }, { 513214 } };      // float: the frame time the fades step by
	inline constexpr SceneRenderer::Engine::Offset kFloatOne{ { 186482 }, { 228662 } };          // float 1.0
	inline constexpr SceneRenderer::Engine::Offset kFadeOnVisible{ { 105485 }, { 98848 } };      // BSFadeNode::OnVisible
	inline constexpr SceneRenderer::Engine::Offset kLeafOnVisible{ { 105588 }, { 98937 } };      // BSLeafAnimNode::OnVisible, which steps the leaf LOD and then calls BSFadeNode's
	inline constexpr SceneRenderer::Engine::Offset kFadeDistance{ { 105506 }, { 98862 } };       // AE 105506(node, camera, float* distance), returns the fade
	// BSFadeNode's fade and LOD globals.
	inline constexpr SceneRenderer::Engine::Offset kFadeOutTime{ { 390878 }, { 513154 } };
	inline constexpr SceneRenderer::Engine::Offset kFadeInAbove{ { 390879 }, { 513155 } };
	inline constexpr SceneRenderer::Engine::Offset kFadeBlendTime{ { 390881 }, { 513157 } };
	inline constexpr SceneRenderer::Engine::Offset kFadeAmountTime{ { 414542 }, { 527615 } };
	// AE reads four separate threshold floats. SE's 98851 indexes two float arrays by node kind, 1 for a fade node and 4 for a tree.
	inline constexpr std::uint64_t kSeLodFadeFarArray = 527618, kSeLodFadeNearArray = 527624;
	inline constexpr std::uint32_t kSeLodKindFade = 1, kSeLodKindTree = 4;
	inline constexpr SceneRenderer::Engine::Offset kLodFadeFar{ { 414546 }, { kSeLodFadeFarArray, 4 * kSeLodKindFade } };
	inline constexpr SceneRenderer::Engine::Offset kLodFadeNear{ { 414553 }, { kSeLodFadeNearArray, 4 * kSeLodKindFade } };
	inline constexpr SceneRenderer::Engine::Offset kTreeLodFadeFar{ { 414547 }, { kSeLodFadeFarArray, 4 * kSeLodKindTree } };
	inline constexpr SceneRenderer::Engine::Offset kTreeLodFadeNear{ { 414554 }, { kSeLodFadeNearArray, 4 * kSeLodKindTree } };
	inline constexpr SceneRenderer::Engine::Offset kLodFadeMinimum{ { 415263 }, { 528314 } };
	inline constexpr SceneRenderer::Engine::Offset kFadeAmountSnapAbove{ { 196368 }, { 242717 } };
	inline constexpr SceneRenderer::Engine::Offset kFadeAmountSnapOffset{ { 186632 }, { 228898 } };
	inline constexpr SceneRenderer::Engine::Offset kFadeSnapRadiusLimit{ { 470092 }, { 230694 } };
	// The height test in BSTreeNode::OnVisible (AE 105604). The switch byte is a field on the culling process, the rest are globals.
	inline constexpr std::size_t kProcessTreeHeightTest = 0x121;                                 // byte on the culling process
	inline constexpr SceneRenderer::Engine::Offset kTreeHeightTestOn{ { 390930 }, { 513192 } };  // byte
	inline constexpr SceneRenderer::Engine::Offset kTreeHeightBase{ { 414568 }, { 527639 } };    // float
	inline constexpr SceneRenderer::Engine::Offset kTreeHeightLimit{ { 390927 }, { 513190 } };   // float
}
