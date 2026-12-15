#pragma once

#include <d3d11.h>
#include <string_view>

/**
 * Per-frame state shared between DCLF's grass draws and the features that normally run inside the engine's
 * grass passes (Grass Optimizations, Grass Collision).
 *
 * While DCLF owns grass no engine grass pass runs, so BSGrassShader::SetupGeometry never runs and
 * nothing hooked there updates. DCLF sets DclfOwned() each frame it owns grass and runs the stood-down
 * callbacks from its own frame point instead; those features stand down while the flag is set and publish
 * what DCLF needs (cull settings, the collision texture) here. Nothing in this header includes DCLF.
 */
namespace GrassShared
{
	/** @brief True on frames DCLF draws grass. Grass Optimizations and Grass Collision stand down while set. */
	bool DclfOwned();
	void SetDclfOwned(bool owned);

	/**
	 * @brief The frame a stood-down callback runs for. The engine's renderer state is not the main view's at DCLF's frame point
	 * (the shadow state's posAdjust holds whatever the last pass set), so what the callbacks would read from it inside the grass pass
	 * comes from here.
	 */
	struct StoodDownFrame
	{
		float eye[3]{};  // the main view's eye (the world root camera's world translation): posAdjust inside the main view's grass pass
	};

	/** @brief Registers a callback for frames DCLF owns grass. Holds at most four; register during PostPostLoad. */
	void OnStoodDownFrame(void (*callback)(const StoodDownFrame& frame));

	/** @brief Runs every stood-down callback in registration order. DCLF calls it on the frames it owns grass. */
	void RunStoodDownFrame(const StoodDownFrame& frame);

	/** @brief Grass Optimizations' cull settings. The defaults are the vanilla-equivalent ones used without it. */
	struct CullSettings
	{
		float FullDetailPixelSize = 16.0f;
		float MinDensity = 1.0f;
		float MeshCostBias = 0.0f;
		float CostBiasStartDistance = 6000.0f;
		float InvisibleFadeCull = 0.0f;
		float RenderDistanceOverride = 0.0f;
		bool EnableEdgeFade = false;
		float EdgeFadeFraction = 0.0f;
		bool EnableOcclusionCulling = true;
		float SimpleShadingPixelSize = 0.0f;
		float OcclusionDepthBias = 0.02f;
		float OcclusionTightness = 0.9f;
		float CollisionDistance = 2048.0f;
		bool EnableMeshLOD = false;
		bool EnableMidLOD = true;
		float MidLODPixelSize = 8.0f;
		bool EnableFarLOD = true;
		float FarLODPixelSize = 4.0f;
		float MeshLODBandPixels = 3.0f;
		bool valid = false;  // true once Grass Optimizations has published
	};

	/** @brief Publishes Grass Optimizations' settings (load, defaults, every settings-panel draw). */
	void PublishSettings(const CullSettings& settings);

	/** @brief The latest published settings, or the vanilla-equivalent defaults (valid false). */
	CullSettings Settings();

	/** @brief Grass Collision's grass wind for one drawn frame. */
	struct WindFrame
	{
		std::array<std::byte, 304> constants{};  // GrassCollision::GrassWindCB
		float stormTime[2]{};                    // the storm waves' extra time, in the grass timer's units: this frame's and the previous frame's
		float direction[2]{ 0.0f, 1.0f };        // the shared wind's, with followShared
		bool followShared = false;               // false: each shape keeps the engine's direction
		float swayScale = 1.0f;                  // multiplies the engine's wind strength
	};

	/** @brief Advances the grass wind by one drawn frame. False when it is not available. Render thread. */
	using WindSource = bool (*)(const float (&a_eye)[3], float a_waveStep, WindFrame& a_out);

	/** @brief Grass Collision registers its wind in PostPostLoad. */
	void SetWindSource(WindSource a_source);

	/** @brief The frame's grass wind, for the frames DCLF owns grass. Call once per drawn frame. False without a source. */
	bool StepWind(const float (&a_eye)[3], float a_waveStep, WindFrame& a_out);

	/**
	 * @brief The id Grass Collision publishes its texture under on its render-graph path (RenderGraph/PublishedResources.h): DCLF's
	 * grass passes read it by this id, ordered after the update.
	 */
	inline constexpr std::string_view kCollisionGraphId = "GrassCollision::Collision";

	/** @brief Grass Collision's displacement texture and its per-frame constants, as RunGrass binds them at t100 and b5. */
	struct Collision
	{
		ID3D11ShaderResourceView* texture = nullptr;  // owned by Grass Collision for the session
		std::array<std::byte, 64> perFrame{};         // GrassCollision::PerFrame, zero-padded
	};

	/** @brief Publishes the collision state of a stood-down frame. */
	void PublishCollision(const Collision& collision);

	/** @brief The latest published collision state; false when none was ever published. */
	bool LatestCollision(Collision& out);
}
