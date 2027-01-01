// Technique 12 (TreeAnim), its record flag, and the TreeParams and WindTimers SetupGeometry derives, used until TreeWindCS has an entry for
// the tree.

#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWindScene.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"

#include <algorithm>
#include <bit>

namespace DCLF::Features::TreeWind
{
	namespace
	{
		// The vtable's downcast to BSLeafAnimNode (BSTreeNode derives from it), or null.
		constexpr std::size_t kAsLeafAnimNodeSlot = 0x1f8 / 8;

		const void* AsLeafAnimNode(const RE::BSFadeNode* a_fadeNode)
		{
			// The engine's "no node" sentinel counts as null.
			if (!a_fadeNode || a_fadeNode == Engine::EmptyFadeNode())
				return nullptr;
			const auto* vtable = *reinterpret_cast<const std::uintptr_t* const*>(a_fadeNode);
			using Fn = const void* (*)(const RE::BSFadeNode*);
			return reinterpret_cast<Fn>(vtable[kAsLeafAnimNodeSlot])(a_fadeNode);
		}

		// The engine's fast inverse square root (0x5f3759df, one Newton step) times x, bit for bit.
		float FastSqrt(float a_value)
		{
			// Signed (`sar`): a fern's uninitialised distance can be negative, and the engine's result then clamps to the maximum amplitude.
			const auto bits = std::bit_cast<std::int32_t>(a_value);
			const float estimate = std::bit_cast<float>(static_cast<std::uint32_t>(0x5f3759df - (bits >> 1)));
			return (1.5f - a_value * 0.5f * estimate * estimate) * estimate * a_value;
		}
	}

	void RegisterObjects(Api::InstallContext& a_context)
	{
		a_context.RegisterTechnique({ .technique = kTechniqueTreeAnim, .objectFlags = kObjectTreeAnim });
	}
}

namespace SceneRenderer::Api
{
	bool DerivesShading(std::uint64_t a_propertyFlags)
	{
		return (a_propertyFlags & static_cast<std::uint64_t>(RE::BSShaderProperty::EShaderPropertyFlag::kTreeAnim)) != 0;
	}

	// As BSLightingShader::SetupGeometry (AE 107300) computes them, without its previousWindTimer write.
	void DeriveShading(const RE::BSFadeNode* a_fadeNode, std::span<float, kShadingBlockWords> a_block)
	{
		using namespace DCLF::Features::TreeWind;
		float* const treeParams = a_block.data() + kBlockTreeParams;
		float* const windTimers = a_block.data() + kBlockWindTimers;
		const void* node = AsLeafAnimNode(a_fadeNode);

		const TreeWindFrame wind = TicketWindFrame();
		treeParams[0] = 0.0f;
		treeParams[1] = wind.windMagnitude;

		// From the squared distance at +0x158. std::sqrt would differ for trees inside the fade band.
		const float distance = node ? FastSqrt(Engine::At<const float>(node, 0x158)) : 0.0f;
		const float maxAmplitude = node ? Engine::At<const float>(node, 0x15c) : 1.0f;
		const float fadeStart = wind.fadeStart;
		const float span = wind.fadeEnd - fadeStart;
		float amplitude = (1.0f - (distance - fadeStart) / span) * maxAmplitude;
		amplitude = std::max(amplitude, 0.0f);
		amplitude = std::min(amplitude, maxAmplitude);
		treeParams[2] = amplitude;
		treeParams[3] = node ? Engine::At<const float>(node, 0x160) : 1.0f;

		const float scale = wind.timerScale;
		windTimers[0] = node ? Engine::At<const float>(node, 0x164) * scale : 0.0f;
		windTimers[1] = node ? Engine::At<const float>(node, 0x168) * scale : 0.0f;
	}
}
