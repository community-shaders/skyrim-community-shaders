#pragma once

#include <atomic>
#include <cstdint>
#include <source_location>

/**
 * @brief CS_ENGINE_READ marks a read of engine memory at its call site. A read inside a CaptureScope is a capture. In development builds any other read of
 * memory the game update writes, made on the render side while the render thread runs, is a race: it is logged once per site and listed in the test
 * report. tools/check-engine-access.py counts the reads without a mark.
 */
namespace Snapshot::EngineReads
{
	enum class Object : std::uint8_t
	{
		Sky,                 // RE::Sky, its weather and climate
		TES,                 // RE::TES, cells and the land
		Player,              // RE::PlayerCharacter
		Camera,              // RE::PlayerCamera, the world root camera, NiCamera state
		ShadowState,         // BSGraphics::RendererShadowState
		GraphicsState,       // BSGraphics::State
		Renderer,            // BSGraphics::Renderer and its render targets
		ShaderManagerState,  // BSShaderManager::State
		Accumulator,         // the current BSShaderAccumulator
		Shaders,             // the engine's current shaders, state flags and BSUtilityShader
		Timer,               // BSTimer and the game time globals
		Calendar,            // RE::Calendar
		Ini,                 // INI and game setting collections, GetINISetting
		UI,                  // RE::UI, MenuControls, MenuTopicManager
		ImageSpace,          // ImageSpaceManager
		Water,               // TESWaterSystem
		Data,                // TESDataHandler, ProcessLists, the grass manager and other game data
		ShadowLights,        // ShadowSceneNode's shadow lights: their NiLights, descriptors, cameras and the selection's results
		Scene,               // a walk of the scene graph: nodes, geometry, properties and materials
		Count
	};

	struct Site
	{
		constexpr Site(Object a_object, std::source_location a_where) noexcept :
			where(a_where), object(a_object) {}
		Site(const Site&) = delete;
		Site& operator=(const Site&) = delete;

#ifdef CS_RELEASE_PROFILE
		void Check() noexcept {}
#else
		void Check() noexcept;
#endif

		std::source_location where;
		Object object;
		std::atomic<std::uint64_t> misplaced{ 0 };
		Site* next = nullptr;  // of the sites with misplaced reads
	};

	/** @brief Reads on this thread are captures while one is alive. Nests. */
	class CaptureScope
	{
	public:
		CaptureScope() noexcept;
		~CaptureScope();
		CaptureScope(const CaptureScope&) = delete;
		CaptureScope& operator=(const CaptureScope&) = delete;
	};

	/** @brief Writes the misplaced reads to the test report. Development builds. */
	void Report();
}

/**
* @brief Reads an engine object with a check and returns the expression exactly as written.
* @code auto* sky = CS_ENGINE_READ(Sky, globals::game::sky);
*/
#define CS_ENGINE_READ(a_object, ...)                                                                                                                  \
	([&]() -> decltype(auto) {                                                                                                                         \
		static constinit ::Snapshot::EngineReads::Site csEngineReadSite{ ::Snapshot::EngineReads::Object::a_object, std::source_location::current() }; \
		csEngineReadSite.Check();                                                                                                                      \
		return (__VA_ARGS__);                                                                                                                          \
	}())

/** @brief For a read with no single expression to wrap. A statement. */
#define CS_ENGINE_READ_MARK(a_object)                                                                                                                  \
	do {                                                                                                                                               \
		static constinit ::Snapshot::EngineReads::Site csEngineReadSite{ ::Snapshot::EngineReads::Object::a_object, std::source_location::current() }; \
		csEngineReadSite.Check();                                                                                                                      \
	} while (false)
