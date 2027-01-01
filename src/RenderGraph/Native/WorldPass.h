#pragma once

#include "Snapshot/FrameSnapshot.h"

#include <array>
#include <cstdint>
#include <optional>

/**
* @brief The render state that CS's points inside RenderWorld draw with. Each point opens a Scope, and its readers ask Current(); outside a
* scope they keep the engine's shadow state. The values are what the engine's pre- and post-resolve (SE 99938/99939,
* AE 106583/106584) set before each point. Render thread.
*/
namespace RenderGraph::Engine::Native::WorldPass
{
	enum class Point : std::uint8_t
	{
		SkyBatch,  // inside the deferred pass
		WaterMask,
		WaterSurface,
		SunQuery,  // the occlusion draw after the post-resolve
		SunGlare,  // the post-resolve's last batch, and first person's glare draw
		Count
	};

	/** @brief What differs between the points. Stencil reference 255, cull mode 1 and write mode 1 hold at each; the other modes are 0. */
	struct State
	{
		std::array<std::int32_t, 3> colours{ -1, -1, -1 };  // RE::RENDER_TARGET, -1 for none
		std::int32_t depth = 0;                             // RE::RENDER_TARGETS_DEPTHSTENCIL
		std::uint32_t depthMode = 0;
		float alphaRef = 128.0f / 255.0f;  // set by the pre-resolve before the sky techniques
		bool shifted = false;              // inside a depth shift window
	};

	/**
	* @brief The LOD depth shift, captured on the game thread. While the console's ToggleDepthShift is on, the engine's resolve lowers the
	* depth range's maximum inside its windows (SE 100407 to 100408, AE 107125 to 107126) and brings the camera's far plane nearer.
	*/
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::RenderWorld;
		bool depthShift = false;  // this update
		float shiftedMax = 1.0f;  // the depth range's maximum inside a window
		// The scene graph's distances and the shift's scale (SE 304860 / AE 254903), for the window's far plane.
		float nearDistance = 0.0f, farDistance = 0.0f, shiftScale = 0.0f;
		bool operator==(const Block&) const = default;
	};

	/** @brief Registers the block's capture, at load. */
	void InstallCapture();

	/** @brief The depth range of the main camera's draws, in (a_shifted) or out of a window. Render thread. */
	std::array<float, 2> DepthRange(bool a_shifted);

	/** @brief The world camera's near and far planes, in (a_shifted) or out of a window. Render thread. */
	std::array<float, 2> CameraPlanes(bool a_shifted);

	/** @brief Marks a depth shift window of CS's RenderWorld driver. */
	class ShiftWindow
	{
	public:
		ShiftWindow();
		~ShiftWindow();
		ShiftWindow(const ShiftWindow&) = delete;
		ShiftWindow& operator=(const ShiftWindow&) = delete;
	};

	/** @brief Whether this thread is inside a depth shift window. */
	bool InShiftWindow();

	/** @brief CameraPlanes inside CS's RenderWorld, else null, and the caller reads the engine's camera. Render thread. */
	std::optional<std::array<float, 2>> CurrentCameraPlanes();

	/** @brief Sets the point while in scope. Nests. Does nothing outside CS's RenderWorld. */
	class Scope
	{
	public:
		explicit Scope(Point a_point);
		~Scope();
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		Point previous;
		bool set = false;
	};

	/** @brief The state of the point in scope, or null outside. */
	const State* Current();

	/** @brief The normals target the frame writes (SE 100460 / AE 107177): the game half's value in the render half, else the engine's rule. */
	std::int32_t NormalsTarget();

	/** @brief The engine's rule: the swap on even frames while SSR is on, else the main one. */
	constexpr std::int32_t NormalsTargetOf(bool a_ssr, std::uint32_t a_frameCounter)
	{
		return a_ssr ? static_cast<std::int32_t>((~a_frameCounter & 1u) | 4u) : 4;
	}

	/** @brief NormalsTargetOf the engine's SSR switch and frame counter, read now. */
	std::int32_t EngineNormalsTarget();

	/** @brief Whether CS's RenderWorld is running on this thread. */
	bool InRenderWorld();

	/**
	* @brief The post-resolve's test for the water blend (SE 99939, AE 106584), after which the surface draws into kRAW_WATER. The render flags
	* that would stop it are never set for the world. Render thread, after the water mask point.
	*/
	bool WaterBlendRuns();

	/** @brief TESWaterSystem's state from the adopted snapshot: 1 or 2 under water, else 0. Render owner. */
	std::int32_t Underwater();

	/** @brief Keeps this render's WaterBlendRuns until the next (the engine's global 528167 / 415112). Render thread. */
	void SetRawWater(bool a_raw);

	bool RawWater();

	/** @brief Whether CS's RenderDepth is running on this thread. DCLF's depth capture then takes the main depth from CS's frame. */
	bool InRenderDepth();

	class RenderDepthScope
	{
	public:
		RenderDepthScope();
		~RenderDepthScope();
		RenderDepthScope(const RenderDepthScope&) = delete;
		RenderDepthScope& operator=(const RenderDepthScope&) = delete;
	};

	class RenderWorldScope
	{
	public:
		RenderWorldScope();
		~RenderWorldScope();
		RenderWorldScope(const RenderWorldScope&) = delete;
		RenderWorldScope& operator=(const RenderWorldScope&) = delete;
	};
}
