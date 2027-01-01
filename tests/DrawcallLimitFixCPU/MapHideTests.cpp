// The world map's hide: the engine stores the nodes' hidden bits, and the frame's value follows after them. Whatever part of that a pass
// of the scene work sees, no object of the world leaves the scene, and a node hidden for another reason still takes its objects out.
#include "Check.h"
#include "SceneRenderer/Scene/Model/MapHide.h"

namespace
{
	/** @brief One of the map's nodes, as the engine and the captures number its stores. */
	struct Game
	{
		std::uint64_t sequence = 0;
		bool bit = false, value = false;
		std::uint64_t stored = 0;

		void Store(bool a_hidden)
		{
			bit = a_hidden;
			stored = ++sequence;
		}
		struct Frame
		{
			std::uint64_t read = 0;
			bool hides = false;
		};
		Frame Capture() { return { ++sequence, value }; }
	};

	/** @brief A pass that has a_frame and every store until now. */
	bool InScene(const Game& a_game, const Game::Frame& a_frame)
	{
		using namespace SceneRenderer::MapHide;
		return !a_game.bit || !LeavesOut(true, a_frame.hides, Ahead(a_game.stored, a_frame.read));
	}

	void OpenAndClose()
	{
		Game game;
		auto frame = game.Capture();
		Require(InScene(game, frame), "the world before the map");
		game.Store(true);
		game.value = true;
		Require(InScene(game, frame), "the map's stores with the frame from before them");
		frame = game.Capture();
		Require(InScene(game, frame) && frame.hides, "the open map");
		game.Store(false);
		game.value = false;
		Require(InScene(game, frame), "the closing stores with the open map's frame");
		frame = game.Capture();
		Require(InScene(game, frame) && !frame.hides, "the closed map");
	}

	/** @brief The menu hides the actors before its scene hides the world. */
	void HiddenBeforeTheMap()
	{
		Game game;
		game.Store(true);
		Require(!InScene(game, game.Capture()), "a hide the value knows nothing of");
		game.value = true;
		Require(InScene(game, game.Capture()), "the same node once the map hides the world");
	}

	void OtherNodes()
	{
		using SceneRenderer::MapHide::LeavesOut;
		Require(LeavesOut(false, true, false) && LeavesOut(false, false, true), "a node that is not the map's");
	}
}

int main()
{
	OpenAndClose();
	HiddenBeforeTheMap();
	OtherNodes();
}
