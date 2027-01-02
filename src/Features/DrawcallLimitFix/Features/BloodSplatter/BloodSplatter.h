#pragma once

#include "RenderGraph/BufferRef.h"

// The engine's screen blood, drawn by an ORG pass at the EngineDraws anchor from ScreenSplatter's root and camera and a snapshot block. The
// engine's batch is not run. Programs are prebuilt at setup, so the first hit never waits.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawFamily.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawProgram.h"
#include "SceneRenderer/EngineAccess/Family/FamilyClient.h"
#include "Snapshot/FrameSnapshot.h"

#include <d3d11.h>
#include <winrt/base.h>

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace DCLF::Features::BloodSplatter
{
	namespace Address
	{
		// The point the engine's flare setup (AE 106979, SE 100269) aims at: the eye plus the sun's direction or the near lights' blend. AE 1.7.104
		// gave it a new id (the call at +0x73).
		inline constexpr Engine::Offset kFlarePoint{ { 106384 }, { 99740 }, { 527758 } };
		// ScreenSplatter::Update writes them.
		inline constexpr Engine::Offset kCtrl{ { 414856 }, { 527909 } };
		inline constexpr Engine::Offset kFlareAlphaScale{ { 391123 }, { 513344 } };
		inline constexpr Engine::Offset kAlphaScale{ { 391124 }, { 513345 } };
		inline constexpr Engine::Offset kShader{ { 414854 }, { 527907 } };
	}

	/** @brief Must match BloodSplatterOrgDraw in BloodSplatter.hlsl. */
	struct DrawConstants
	{
		float worldViewProj[4][4];         // VS b2 c0-c3 (rows)
		float lightLoc[4];                 // VS b2 c4
		float ctrl[4];                     // VS b2 c5
		float alpha[4];                    // PS b2 c0
		std::uint32_t textures[4];         // t0-t3
		std::uint32_t samplers[4];         // s0-s3
		RenderGraph::BufferRef vertexRef;  // the vertex stage pulls vertices through this
		RenderGraph::BufferRef indexRef;
		std::uint32_t vertexLayout[2];
		std::uint32_t vertexStride;
		std::uint32_t firstIndex;
	};
	static_assert(sizeof(DrawConstants) == 176, "BloodSplatterOrgDraw's layout");

	struct Draw
	{
		Family::ProgramKey key;
		std::shared_ptr<const void> program;  // a RasterProgram
		std::uint32_t indexCount = 0;
		Family::Viewport viewport;
		DrawConstants constants{};
	};

	struct Run
	{
		std::vector<Draw> draws;
		Family::Owners owners;
	};

	struct DrawInputs
	{
		bool flare = false;
		// Held, as the views are: a plugin may replace a held geometry's mesh or textures before the draw.
		winrt::com_ptr<ID3D11Buffer> vertexBuffer, indexBuffer;
		std::uint64_t vertexDesc = 0;
		std::uint32_t triangles = 0;
		float worldViewProj[4][4]{};
		float alpha = 0.0f;                                               // a flare's without the flare scale, which the render side takes from its camera
		std::array<winrt::com_ptr<ID3D11ShaderResourceView>, 4> views{};  // unwrapped; null where the technique samples nothing
		bool operator==(const DrawInputs&) const = default;
	};

	/**
	 * @brief The game's inputs (Snapshot::BlockId::ScreenBlood). ScreenSplatter::Update writes the first three. The geometries are held, so the
	 * render side never walks the live root.
	 */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::ScreenBlood;
		float ctrl = 0.0f;  // VS Ctrl: fBloodSplatterFlareOffsetScale
		float alphaScale = 0.0f;
		float flareAlphaScale = 0.0f;
		// The world point the flare comes from, when a light gives one.
		std::array<float, 3> flarePoint{};
		bool hasFlarePoint = false;
		std::vector<DrawInputs> draws;  // RenderBatches' order: the flares, then the splatters
		std::vector<Snapshot::EngineRef> geometries;
		std::string refused;  // why the draws could not be taken
		bool operator==(const Block&) const = default;
	};

	/** @brief Game thread, world snapshots. */
	void CaptureBlock(Snapshot::Builder& a_builder);

	Api::Feature Feature();

	void InstallHooks();
	void PreflightHooks();

	// Render thread, except Setup.
	namespace BloodSplatterDraws
	{
		/** @brief Main thread, at CS's setup. */
		void Setup();
		Family::Client<Run>& Clients();
		Family::EngineDrawPrograms& Programs();
	}
}
