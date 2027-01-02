#include "EnginePorts/Bink/Bink.h"
#include "Snapshot/EngineReads.h"

#include "EnginePorts/Bink/BinkGraph.h"
#include "Features/HDRDisplay.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameAnchorsHost.h"
#include "Utils/Logging.h"

#include <algorithm>
#include <mutex>
#include <source_location>
#include <string>
#include <unordered_map>
#include <vector>

// The movie player's hooks. A tick draws on the render graph, lags or is a tap error. The engine never draws the tiles.
namespace RenderGraph::Engine::Bink
{
	namespace
	{
		// BSMoviePlayer is 0x30 bytes.
		constexpr std::size_t kPlayerTiles = 0x08;
		constexpr std::size_t kPlayerMode = 0x24;
		// Mode 1 is the blocking play loop, whose ticks present themselves. Mode 2 is ticked only by MoviePlayer::TickInFrame (SE 87920, AE 90293),
		// which nothing calls.
		constexpr std::uint32_t kModeBlocking = 1;

		// The tile set BSMovie::CreateTileTextures returns is 0x70 bytes, followed by the texture pointers.
		constexpr std::size_t kSetTileCount = 0x18;
		constexpr std::size_t kSetColumns = 0x1C;
		constexpr std::size_t kSetRows = 0x20;
		constexpr std::size_t kSetEdgeWidth = 0x24;
		constexpr std::size_t kSetEdgeHeight = 0x28;
		constexpr std::size_t kSetTileSize = 0x34;
		constexpr std::size_t kSetTextures = 0x38;

		template <class T>
		T Read(const void* a_base, std::size_t a_offset)
		{
			return *reinterpret_cast<const T*>(reinterpret_cast<const std::byte*>(a_base) + a_offset);
		}

		bool Blocking(std::uintptr_t a_player)
		{
			return Read<std::uint32_t>(reinterpret_cast<const void*>(a_player), kPlayerMode) == kModeBlocking;
		}

		/** @brief Renderer::Lock, at Renderer +0x2790 SE or +0x27F0 AE. The startup logo's thread holds it for the whole sequence. */
		bool HoldsRendererLock()
		{
			auto* renderer = CS_ENGINE_READ(Renderer, RE::BSGraphics::Renderer::GetSingleton());
			if (!renderer)
				return false;
			const auto* lock = reinterpret_cast<const CRITICAL_SECTION*>(reinterpret_cast<const std::byte*>(renderer) + REL::Relocate(0x2790, 0x27F0));
			return lock->OwningThread == reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(::GetCurrentThreadId()));
		}

		/**
		 * @brief Claims rendering at the start of a blocking movie's first tick, since its thread only takes it at Renderer::Begin, after Eligible ran.
		 * The tick has parked the render thread (MovieTickScope), and nothing else renders until the movie ends on the two threads it claims for:
		 * - the main thread (the intro movie, and PlayBink from the console or Papyrus): the updates that wake the render thread wait for the movie;
		 * - a thread that holds Renderer::Lock (the startup logo).
		 * On any other thread the game would go on rendering beside the movie, so the tick stays a tap error.
		 */
		void ClaimForBlockingTick(std::uintptr_t a_player)
		{
			if (!a_player || FrameAnchors::IsRenderOwner() || !Blocking(a_player))
				return;
			const bool main = FrameAnchors::IsMainThread();
			if (!main && !HoldsRendererLock())
				return;
			FrameAnchors::ClaimRenderOwnership();
			logger::info("[ORG] Bink: a blocking movie on thread {} ({}) takes rendering at its tick's start{}", ::GetCurrentThreadId(),
				main ? "the main thread" : "under Renderer::Lock", FrameAnchors::IsRenderOwner() ? "" : " (the claim did not take: the tick is a tap error)");
		}

		/** @brief The engine's in-frame flag (SE 525009, set by Renderer::Begin), read as the tick does, from the BGSMoviePlayer's vfunc +0x58. */
		bool EngineInFrame()
		{
			static REL::Relocation<void**> player{ REL::RelocationID(525733, 412214) };
			void* const object = *player;
			if (!object)
				return false;
			using InFrame = bool (*)(void*);
			const auto* const vtable = *reinterpret_cast<InFrame* const*>(object);
			return vtable[0x58 / sizeof(void*)](object);
		}

		/**
		 * @brief A blocking tick must start between frames, so its own Begin starts a Bink frame. Inside an open frame it would skip that Begin and
		 * present a frame described as another kind, so it is a tap error.
		 */
		void CheckFrameBoundary(std::uintptr_t a_player)
		{
			if (!a_player || !FrameAnchors::IsRenderOwner() || !Blocking(a_player) || !EngineInFrame())
				return;
			const auto& frame = Frame::Driver::Current();
			Frame::Driver::NoteTapError(Frame::Driver::TapError::NotDeclared, Frame::SegmentId::Count,
				fmt::format("a blocking movie tick on thread {} began inside frame {} ({}), so its frames cannot be Bink frames; a movie must start between frames",
					::GetCurrentThreadId(), frame.frame, Frame::KindName(frame.kind)));
		}

		struct Record
		{
			Layout layout;
			std::uint32_t tileSize = 0;
			std::vector<const void*> blocks;
			std::shared_ptr<Graph::Movie> movie;
			bool movieFailed = false;
			std::uint64_t graphFrames = 0;
		};

		struct Records
		{
			std::mutex mutex;  // tile sets are made and freed on the playing thread, which for the logo is not the main thread
			std::unordered_map<const void*, Record> sets;
		};

		Records& GetRecords()
		{
			static Records s_records;
			return s_records;
		}

		struct Tick
		{
			std::uintptr_t player = 0;
			const void* set = nullptr;
			std::shared_ptr<Graph::Movie> movie;  // null means nothing draws the tiles this tick
			bool lags = false;                    // decoded on the graph, but its frame is not queued
			std::vector<const void*> blocks;

			std::uint32_t TileOf(const void* a_block) const
			{
				const auto found = std::find(blocks.begin(), blocks.end(), a_block);
				return found == blocks.end() ? UINT32_MAX : static_cast<std::uint32_t>(found - blocks.begin());
			}
		};

		thread_local Tick* t_tick = nullptr;

		/** @brief False. */
		bool RefuseBinkTick(std::string_view a_why, const std::source_location& a_where = std::source_location::current())
		{
			Frame::Driver::NoteTapError(Frame::Driver::TapError::EngineDraw, Frame::SegmentId::Count, fmt::format("a Bink movie tick: {}", a_why), a_where);
			return false;
		}

		/** @brief Every case the port does not cover is a tap error. */
		bool Eligible(std::uintptr_t a_player, const void* a_set)
		{
			if (!a_player || !a_set)
				return false;
			if (!Blocking(a_player))
				return RefuseBinkTick("its player is not in mode 1 (no caller ticks another mode in SE or AE)");
			// Blocking movies have claimed rendering by now (ClaimForBlockingTick).
			if (!FrameAnchors::IsRenderOwner())
				return RefuseBinkTick(fmt::format("it plays on thread {}, which does not own rendering", ::GetCurrentThreadId()));
			return true;
		}

		/** @brief Makes the tile set's graph side once. Render thread. */
		bool StartGraphTick(Tick& a_tick)
		{
			auto& records = GetRecords();
			std::scoped_lock lock(records.mutex);
			const auto found = records.sets.find(a_tick.set);
			if (found == records.sets.end())
				return RefuseBinkTick("its tile set was not recorded at creation (a tile layout the port does not expect)");
			auto& record = found->second;
			if (!record.movie && !record.movieFailed) {
				record.movie = Graph::CreateMovie(record.layout, record.tileSize);
				record.movieFailed = !record.movie;
			}
			if (!record.movie)
				return RefuseBinkTick("the graph's movie could not be made");
			a_tick.movie = record.movie;
			a_tick.blocks = record.blocks;
			return true;
		}

		void GraphDrew(const void* a_set)
		{
			auto& records = GetRecords();
			std::scoped_lock lock(records.mutex);
			if (const auto found = records.sets.find(a_set); found != records.sets.end())
				++found->second.graphFrames;
		}

		/** @brief BSMoviePlayer::Tick (SE 87890, AE 90259). Decodes, clears kFRAMEBUFFER, draws the tiles and presents unless in mode 2. */
		struct PlayerTick
		{
			static std::uint64_t thunk(std::uintptr_t a_player, std::uintptr_t a_arg2, std::uintptr_t a_arg3, std::uintptr_t a_arg4)
			{
				const Frame::Driver::MovieTickScope frameKind;
				Tick tick;
				tick.player = a_player;
				tick.set = a_player ? Read<const void*>(reinterpret_cast<const void*>(a_player), kPlayerTiles) : nullptr;
				ClaimForBlockingTick(a_player);
				CheckFrameBoundary(a_player);
				// A lagging tick decodes into the graph's staging too, but queues nothing.
				if (Eligible(a_player, tick.set)) {
					tick.lags = !Graph::Begin();
					StartGraphTick(tick);
				}
				auto* const outer = std::exchange(t_tick, &tick);
				const auto result = func(a_player, a_arg2, a_arg3, a_arg4);
				t_tick = outer;
				if (tick.movie)
					Graph::EndTick(*tick.movie);
				return result;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Renderer::LockTexture (SE 75514, AE 77306). A graph tick's tile goes to the staging buffer. */
		struct LockTexture
		{
			static bool thunk(void* a_renderer, const void* a_block, std::uint32_t a_mapType, D3D11_MAPPED_SUBRESOURCE* a_mapped)
			{
				if (auto* tick = t_tick; tick && tick->movie && a_block && a_mapped) {
					if (const auto tile = tick->TileOf(a_block); tile != UINT32_MAX) {
						std::uint32_t rowPitch = 0;
						if (auto* data = Graph::Lock(*tick->movie, tile, rowPitch)) {
							a_mapped->pData = data;
							a_mapped->RowPitch = rowPitch;
							a_mapped->DepthPitch = 0;
							return true;
						}
						// Only an allocation failure leaves no staging buffer.
						RenderGraph::Fatal("Bink", "no staging buffer for a movie frame");
					}
				}
				return func(a_renderer, a_block, a_mapType, a_mapped);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Renderer::UnlockTexture (SE 75515, AE 77307). Nothing for a tile a graph tick locked. */
		struct UnlockTexture
		{
			static void thunk(void* a_renderer, const void* a_block)
			{
				if (auto* tick = t_tick; tick && tick->movie && tick->TileOf(a_block) != UINT32_MAX)
					return;
				func(a_renderer, a_block);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief BSMovie::DrawTiles (SE 87907, AE 90279). Withheld on a graph tick, whose frame goes to the Present anchor. */
		struct DrawTiles
		{
			static void thunk(const void* a_set)
			{
				auto* tick = t_tick;
				// With HDR on the tiles go into the UI texture. The composite leaves the scene out for a tick that lags too, so it does not show through.
				if (auto& hdr = globals::features::hdrDisplay; hdr.loaded)
					hdr.PrepareMovieDraw();
				if (tick && tick->movie && !tick->lags && a_set == tick->set && Graph::Queue(tick->movie)) {
					GraphDrew(a_set);
					return;
				}
				if (!tick)
					RefuseBinkTick("a tile draw outside a movie tick");
				else if (tick->movie && !tick->lags) {
					static Util::ReasonLog s_nothing("[ORG] Bink: a tick drew nothing");
					s_nothing.Report("no decoded frame");
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief BSMovie::CreateTileTextures (SE 87904, AE 90275). */
		struct CreateTileTextures
		{
			static void* thunk(std::uint32_t a_width, std::uint32_t a_height, std::int32_t a_bytesPerPixel, std::uint64_t a_tileSize, float a_scale, float a_x, float a_y)
			{
				void* const set = func(a_width, a_height, a_bytesPerPixel, a_tileSize, a_scale, a_x, a_y);
				if (!set)
					return set;
				const auto [screenWidth, screenHeight] = RE::BSGraphics::Renderer::GetScreenSize();
				Record record;
				record.tileSize = Read<std::uint32_t>(set, kSetTileSize);
				record.layout = MakeLayout(a_width, a_height, Read<std::uint32_t>(set, kSetTileSize), Read<std::uint32_t>(set, kSetColumns), Read<std::uint32_t>(set, kSetRows),
					Read<std::uint32_t>(set, kSetEdgeWidth), Read<std::uint32_t>(set, kSetEdgeHeight), a_scale, a_x, a_y, screenWidth, screenHeight);
				const auto count = Read<std::uint32_t>(set, kSetTileCount);
				const auto* textures = Read<void* const*>(set, kSetTextures);
				if (a_bytesPerPixel != 4 || !textures || count != record.layout.tiles.size()) {
					logger::warn("[ORG] Bink: a {}x{} movie's tiles are not the layout the port expects ({} tiles, {} computed); its ticks are tap errors", a_width,
						a_height, count, record.layout.tiles.size());
					return set;
				}
				record.blocks.assign(textures, textures + count);
				auto& records = GetRecords();
				std::scoped_lock lock(records.mutex);
				records.sets[set] = std::move(record);
				return set;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Before the tile set is freed. */
		void Forget(const void* a_set)
		{
			if (!a_set)
				return;
			bool graphMovie = false;
			{
				auto& records = GetRecords();
				std::scoped_lock lock(records.mutex);
				const auto found = records.sets.find(a_set);
				if (found == records.sets.end())
					return;
				const auto& record = found->second;
				graphMovie = record.movie != nullptr;
				if (graphMovie || record.graphFrames)
					logger::info("[ORG] Bink: a {}x{} movie ended: {} frames drawn by the render graph", record.layout.videoWidth, record.layout.videoHeight,
						record.graphFrames);
				records.sets.erase(found);
			}
			if (graphMovie && FrameAnchors::IsRenderOwner())
				Graph::MovieEnded();
		}

		/** @brief BSMovie::FreeTiles (SE 87905, AE 90276). SE's play loop calls it directly. */
		struct FreeTiles
		{
			static void thunk(void* a_set)
			{
				Forget(a_set);
				func(a_set);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief BSMoviePlayer::Close (SE 87891, AE 90260), with FreeTiles inlined on AE. */
		struct ClosePlayer
		{
			static void thunk(std::uintptr_t a_player)
			{
				if (a_player)
					Forget(Read<const void*>(reinterpret_cast<const void*>(a_player), kPlayerTiles));
				func(a_player);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void InstallHooks()
	{
		logger::info("Hooking the Bink movie player");
		stl::detour_thunk<PlayerTick>(REL::RelocationID(87890, 90259));
		stl::detour_thunk<LockTexture>(REL::RelocationID(75514, 77306));
		stl::detour_thunk<UnlockTexture>(REL::RelocationID(75515, 77307));
		stl::detour_thunk<DrawTiles>(REL::RelocationID(87907, 90279));
		stl::detour_thunk<CreateTileTextures>(REL::RelocationID(87904, 90275));
		stl::detour_thunk<FreeTiles>(REL::RelocationID(87905, 90276));
		stl::detour_thunk<ClosePlayer>(REL::RelocationID(87891, 90260));
		if (!PlayerTick::func.address() || !LockTexture::func.address() || !UnlockTexture::func.address() || !DrawTiles::func.address() ||
			!CreateTileTextures::func.address() || !FreeTiles::func.address() || !ClosePlayer::func.address())
			RenderGraph::Fatal("Bink", "a function of the movie player could not be hooked, so movies would not be drawn");
	}
}
