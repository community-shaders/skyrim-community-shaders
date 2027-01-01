#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include <d3d11.h>
#include <winrt/base.h>

#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Shading/MaterialPortFrame.h"
#include "Snapshot/EngineReads.h"

namespace RE
{
	class NiAVObject;
}

struct ID3D11ShaderResourceView;

namespace SceneRenderer::GeometryPort
{
	struct PipelineFrame;
}

namespace SceneRenderer
{
	/** @brief What SetupTechnique reads of the engine. */
	struct TechniqueInputs
	{
		std::array<float, 4> highDetailRange{};  // LodHighDetailRange (AE 390958), less the margin AE 470029 in z and w
		ID3D11ShaderResourceView* shadowMask = nullptr;
		std::uint32_t shadowMaskFilter = 0;  // t14's (iShadowMaskQuarter)
		bool shadowMaskSized = false;        // the texture exists, so shadowMaskInverseSize is set
		std::array<float, 2> shadowMaskInverseSize{};
		bool fog = false;  // the scene graph's fog property (AE 107320)
		float fogNear = 0.0f, fogFar = 0.0f, fogPower = 0.0f, fogClamp = 0.0f;
		std::array<float, 3> fogNearColor{}, fogFarColor{};
		float invFrameBufferRange = 0.0f;
		std::array<float, 2> effectFiltering{};                // BSEffectShader::SetupTechnique's FilteringParam
		std::array<float, 3> colourClamp{ 1.0f, 1.0f, 1.0f };  // fLightingOutputColourClampPost{Lit,Env,Spec}
	};

	/**
	 * @brief The engine's frame globals the scene reads, captured once per game update by the frame start's game half, after the engine's
	 * update and before the culls. Scene work reads the capture its frame carries, and the render thread its ticket's.
	 */
	struct FrameGlobals
	{
		bool loading = false;
		bool interior = false;
		double gameTime = 0.0;                     // FrameSnapshot::gameTime of the snapshot being built
		std::array<std::uint32_t, 4> decalBias{};  // per decal group, 0 unused
		// [LightingShader] specular and envmap LOD fade thresholds.
		float specularStart = 0.09f, specularEnd = 0.10f, envmapStart = 0.09f, envmapEnd = 0.10f;
		float refractionStart = 0.025f, refractionEnd = 0.03f;  // fRefractionLODFade*
		float decalStart = 0.05f, decalEnd = 0.06f;             // fDecalLODFade*
		// For StaticShadowBits: whether the main accumulator exists, and its deferred-shadow byte at +0x178.
		bool accumulator = false;
		std::uint8_t accumulatorDeferredShadow = 0, noSunShadowDir = 0, screenDoorFades = 0;
		// The sun lights this interior (Extensions::SunCasterRules::sunlitInterior), though the engine gives no pass ShadowDir there.
		bool sunlitInterior = false;
		// The fade update's constants.
		std::uint8_t fadesOn = 0, fadeLodUpdates = 0;
		float fadeSpecialA = 0.0f, fadeSpecialB = 0.0f;  // AE 414551, the metric override, and AE 186426
		float fadeDistanceMult = 0.0f, fadeOutThreshold = 0.0f, fadeDefaultScale = 0.0f, metricScale = 0.0f;
		std::array<float, 16> fadeTypeDivisors{};
		float lodRadiusBase = 0.0f, lodExponentScale = 0.0f, lodPowBase = 0.0f;  // AE 105487's scale: AE 390882, AE 390887, AE 390883
		std::array<float, 3> eye{};
		float lodAdjust = 0.0f;
		std::shared_ptr<const GeometryPort::PipelineFrame> pipeline;
		// For ExtrasFrame: the land blend position with its switch, and ProjectedUVParams3.
		std::array<float, 3> landBlend{};
		std::array<float, 4> projectedGlobals{};
		std::array<float, Extensions::kFrameGlobalsFloats> features{};
		// Roots whose hidden bit the culls change around the scene's views, as each view sees it. Sorted.
		std::vector<std::pair<const RE::NiAVObject*, bool>> cullHidden;
		// Changes with any bit under a view root in cullHidden. No hidden event stands for them: the bits are the last culls', so a later
		// store is first seen by a capture after its event.
		std::uint64_t viewRootBits = 0;
		// Taken just before cullHidden was read. A hidden event numbered after it may be newer than the captured bit, so it is announced again.
		std::uint64_t cullHiddenSequence = 0;
		// The world map hides the world: every view skips the objects marked kObjectMapHidden.
		bool mapHidesWorld = false;
		// Taken just before mapHidesWorld was read. A hidden event numbered from it on is ahead of the value.
		std::uint64_t mapSequence = 0;
		// Geometry keys under the first-person root, sorted. Null without a root or while loading. A new list whenever the members change.
		std::shared_ptr<const std::vector<const RE::NiAVObject*>> firstPersonGeometry;
		// The player's third-person root and its reference (keys, never dereferenced). The walk keeps its members whatever its hidden bit, and
		// the ticket's rows hide them (kHiddenBoundRadius), so a pov switch shows or hides the body with the camera of the same update.
		const RE::NiAVObject* thirdPersonRoot = nullptr;
		const void* thirdPersonOwner = nullptr;
		bool thirdPersonHidden = false;
		std::uint32_t membershipWitness = 0;
		TechniqueInputs technique;
		// On technique.shadowMask, which the technique rows name and the scene work asks a binding for later.
		winrt::com_ptr<ID3D11ShaderResourceView> shadowMaskHeld;
		MaterialPort::MaterialFrame material;

		/** @brief Game half of the frame start, once per game update. */
		static std::shared_ptr<const FrameGlobals> Capture();
		/** @brief Render half of the frame start: the ticket's capture becomes the render owner's Current(). */
		static void Adopt(std::shared_ptr<const FrameGlobals> a_globals);
		/**
		 * @brief Game thread, at the first-person cull's point. Records every node's hidden bit under a_root as the culls saw it, which the next
		 * capture uses in place of its own read.
		 */
		static void NoteFirstPersonCulled(const RE::NiAVObject* a_root);
		/** @brief Main thread, for the hidden sweep. A bit that differs from the first-person subtree's becomes its event. */
		static void NoteFirstPersonBit(const RE::NiAVObject& a_object, bool a_hidden);
		/** @brief Native, game thread: binds the capture for the rest of the game half. A repeated render binds its ticket's again. */
		static void BeginGameHalf(std::shared_ptr<const FrameGlobals> a_globals);
		static void EndGameHalf();
		/** @brief Native, game thread: the newest game half's capture, for a copy made at a plugin's call outside one. Null before the first. */
		static std::shared_ptr<const FrameGlobals> OfUpdate();
		/** @brief This thread's: its Scope's, the game half's on the game thread, or the adopted one on the render owner. Fatal on any other. */
		static const FrameGlobals& Current();

		/** @brief Binds a capture to this thread. Engine reads inside it count as captures (Snapshot/EngineReads.h). */
		class Scope
		{
		public:
			explicit Scope(std::shared_ptr<const FrameGlobals> a_globals);
			~Scope();
			Scope(const Scope&) = delete;
			Scope& operator=(const Scope&) = delete;

		private:
			std::shared_ptr<const FrameGlobals> held;
			const FrameGlobals* previous = nullptr;
			Snapshot::EngineReads::CaptureScope capture;
		};
	};
}
