#pragma once

#include <cstdint>

namespace SceneRenderer
{
	/**
	 * @brief What woke the scene pump: a source wakes a pass only when its effect is wanted before the frame's own pass. The hidden, leaf,
	 * value and property sources wake only outside the frame's render (Main::Draw to Present), since inside it the engine sets and undoes
	 * them for its own views. Per-frame queues never wake.
	 */
	enum class SceneWake : std::uint8_t
	{
		FrameInput,
		Attach,
		Detach,
		Hidden,
		Leaf,  // a geometry's property or alpha was swapped
		PropertyUpdate,
		AlphaUpdate,
		PropertyEvent,  // a property's flags, material or controller (SceneEvents)
		SwitchEvent,
		TextureReply,
		Catalog,           // a new pipeline catalog
		LoadDrain,         // a Present or frame start under a load screen
		Capture,           // the game half's captures for the pass
		Channel,           // a feature's stacked event, or Extensions::WakeComponents
		Holders,           // a holder census wants the scene lane's counts
		PublicationTaken,  // the snapshot builder took the publication that held changes back
		Count
	};
	/** @brief A load pushes thousands of these a frame. A switch without a default, so a new source is asked about. */
	constexpr bool IsEngineEvent(SceneWake a_source)
	{
		switch (a_source) {
		case SceneWake::Attach:
		case SceneWake::Detach:
		case SceneWake::Hidden:
		case SceneWake::Leaf:
		case SceneWake::PropertyUpdate:
		case SceneWake::AlphaUpdate:
		case SceneWake::PropertyEvent:
		case SceneWake::SwitchEvent:
			return true;
		case SceneWake::FrameInput:
		case SceneWake::TextureReply:
		case SceneWake::Catalog:
		case SceneWake::LoadDrain:
		case SceneWake::Capture:
		case SceneWake::Channel:
		case SceneWake::Holders:
		case SceneWake::PublicationTaken:
		case SceneWake::Count:
			return false;
		}
		return false;
	}
	/**
	 * @brief Any thread, after the push it announces. A wake while a pass runs queues one more. Does nothing before StartScenePump, while
	 * passes run inline, or for engine events during a load screen.
	 */
	void WakeScenePass(SceneWake a_source);
	inline void WakeScenePropertyEvent() { WakeScenePass(SceneWake::PropertyEvent); }
	inline void WakeSceneTextureReply() { WakeScenePass(SceneWake::TextureReply); }
	/** @brief Holds the engine events' wakes. */
	void SetScenePassLoading(bool a_loading);

	/** @brief Folds this thread's wakes into one when the outermost batch ends. */
	class ScenePassWakeBatch
	{
	public:
		ScenePassWakeBatch();
		~ScenePassWakeBatch();
		ScenePassWakeBatch(const ScenePassWakeBatch&) = delete;
		ScenePassWakeBatch& operator=(const ScenePassWakeBatch&) = delete;
	};
}
