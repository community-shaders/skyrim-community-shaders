#pragma once

#include "RenderGraph/Engine/ImageSpace/ImageSpace.h"
#include "Snapshot/FrameSnapshot.h"
#include "Snapshot/Retire.h"

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <winrt/base.h>

struct ID3D11ShaderResourceView;
struct ID3D11Texture2D;

/**
* @brief The face tint bakes in native mode, split into a game half and a render half.
*
* The engine queues a job when an actor's head needs a tint texture (BSFaceGenManager::PrepareHeadPartForShaders, the race menu).
* Its FaceGen::UpdatePending (SE 26455, AE 27041), called by Main::DrawFrame and the loading loop, draws each job's sixteen masks with
* ISAlphaBlend into kPLAYER_FACEGEN_TINT, copies that into a new texture, hands the texture to the head's NiSourceTexture (+0x48) and
* frees the job. In native the engine's two calls are gone:
* - Game half, in the capture: the queue is drained under its lock. Each job becomes a Bake (its masks, its rows, the head's
*   own texture for the result) and is freed as the engine frees it. A bake stays in the block until the render side reports it
*   done. UpdatePending gave the head a new texture; a bake fills the one the head has, because Drawcall Limit Fix keeps the
*   view a face material named when it was captured. A head without a usable texture (one another plugin made, say) is given a
*   new one from CreateRenderTexture with a warning, and Drawcall Limit Fix captures again the player's materials that name it.
*   The race menu's jobs have no head: the engine's face then reads kPLAYER_FACEGEN_TINT itself. Here the player's face material gets
*   one texture of its own, and is captured again once its bake is done.
* - Render half, at each world frame's start. The head's texture starts as zeros (the native device zeroes a texture made without
*   contents, as D3D11 drivers and DXVK do). One bake at a time is drawn as the face tint step (ImageSpace::StageFaceTint). The next world frame copies
*   kPLAYER_FACEGEN_TINT into the head's texture, once the step's stage has been submitted, and reports it done. No engine call.
*
* Bakes are identified by serial, so a repeated snapshot draws nothing new and a dropped one loses no bake (it stays in the next
* block until reported). Guest and plain D3D11 install nothing and keep the engine's calls.
*/
namespace Snapshot::FaceTint
{
	/** @brief The engine's name (SE and AE) for the texture it points the player's face material at on a race menu tint change. */
	inline constexpr const char* kPlayerFaceTint = "Player face tint";

	/**
	 * @brief Told of the face tint textures a batch of bakes replaced, main thread: the scene renderer's material writes, which set
	 * it at static initialisation.
	 */
	inline void (*tintsReplaced)(std::vector<RE::NiPointer<RE::NiSourceTexture>> a_heads) = nullptr;

	/** @brief One queued job's bake. Made and let go on the main thread; the render side reads it through the adopted snapshot. */
	struct Bake
	{
		Bake() = default;
		Bake(const Bake&) = delete;
		Bake& operator=(const Bake&) = delete;
		~Bake();

		std::uint64_t serial = 0;
		std::array<EngineRef, 16> masks;                       // the masks' NiSourceTextures, kept alive with their views
		std::array<ID3D11ShaderResourceView*, 16> views{};     // their views (unwrapped), null for an unset or depth slot
		RenderGraph::Engine::ImageSpace::TintRows rows;        // ISAlphaBlend's pixel rows from the job's param
		EngineRef head;                                        // the head's NiSourceTexture, which keeps its texture alive
		// The same texture when the job had no head: the race menu's bake of the player's face, whose material is captured again when done.
		RE::NiPointer<RE::NiSourceTexture> playerFace;
		// The head's texture (unwrapped), the result, and kPLAYER_FACEGEN_TINT's texture (unwrapped). Each holds a reference: the
		// render side copies between them a frame or more after the capture, and a released handle can name another texture by then.
		winrt::com_ptr<ID3D11Texture2D> destination;
		winrt::com_ptr<ID3D11Texture2D> source;
	};

	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::FaceTint;
		std::vector<std::shared_ptr<const Bake>> bakes;  // serial order, not yet reported done
		bool operator==(const Block& a_other) const
		{
			return bakes.size() == a_other.bakes.size() && (bakes.empty() || (bakes.front() == a_other.bakes.front() && bakes.back() == a_other.bakes.back()));
		}
	};

	/** @brief Native only, at hook install: removes the engine's two UpdatePending calls and registers the capture. */
	void InstallHooks();

	/** @brief Render owner, at each Renderer::Begin after the engine's Begin. Native world frames only. */
	void RenderFrame();

	/** @brief The counters since the last call, as part of the side effects line. Empty outside native. */
	std::string TakeStatsLine();

	/**
	* @brief The heads (NiSourceTextures) of the engine's queued tint jobs, read under the queue's lock. Any mode. Guest's Drawcall Limit
	* Fix reads them before UpdatePending gives those heads new textures. A job with no head, as the race menu queues, gives a null.
	*/
	std::vector<RE::NiPointer<RE::NiSourceTexture>> QueuedHeads();
}
