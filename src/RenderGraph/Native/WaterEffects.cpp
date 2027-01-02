// Native's SetupSunAndSky and RenderWaterEffects: the game halves run on the game thread, the water draws at CS's point.

#include "RenderGraph/Native/WaterEffects.h"

#include "EnginePorts/CodeCheck.h"
#include "EnginePorts/ForeignHooks/ForeignHooks.h"
#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "Features/DrawcallLimitFix/Features/Reflection/ReflectionFaces.h"
#include "Globals.h"
#include "RenderGraph/Async/EventQueue.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Native/EngineAccess.h"
#include "RenderGraph/Native/Native.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/GameCamera.h"
#include "Snapshot/Holders.h"
#include "Snapshot/Publication.h"
#include "Snapshot/Retire.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <iterator>
#include <string>
#include <utility>

namespace RenderGraph::Engine::Native::WaterEffects
{
	static_assert(RE::RENDER_TARGET::kWATER_DISPLACEMENT == 8 && RE::RENDER_TARGET::kWATER_DISPLACEMENT_SWAP == 9,
		"RenderDisplacement resets the displacement pair to targets 8 and 9");

	namespace
	{
		using Access::Field;
		using Access::Global;

		constexpr std::string_view kArea = "native water effects";

		/** @brief Puts T's thunk in place of a_site's call: the engine's a_target, or another plugin's hook, which then does not run. Fatal
		*  when it is no call. */
		template <class T>
		void ReplaceCall(const char* a_what, std::uintptr_t a_site, REL::RelocationID a_target)
		{
			CodeCheck::RequireSkippingCall(kArea, a_what, a_site, a_target.address(), "while CS draws the game");
			stl::write_thunk_call<T>(a_site);
			ForeignHooks::NoteReplacedCall(a_site, a_target);
		}

		/** @brief Fatal unless a_site holds the engine's own code. */
		void RequireBytes(const char* a_what, std::uintptr_t a_site, std::initializer_list<std::uint8_t> a_bytes)
		{
			const auto* bytes = reinterpret_cast<const std::uint8_t*>(a_site);
			std::size_t i = 0;
			for (const auto expected : a_bytes)
				if (bytes[i++] != expected)
					RenderGraph::Fatal("native water effects", fmt::format("{} at {:#x} is not the engine's code; another plugin may have patched it", a_what, a_site));
		}

		REL::RelocationID WaterUpdateId() { return REL::RelocationID(31383, 32174); }

		bool installed = false;
		std::uint64_t sunAndSky = 0;
		std::atomic<std::int32_t> displacementTarget{ Simulation{}.newest };  // Simulation::newest, for the water draws' recorders

		// Game thread: the update being captured, and what its water test uses.
		Work* building = nullptr;
		RE::NiPoint3 eye{};
		float farDistance = 0.0f;
		bool haveEye = false;

		using Queue = ::RenderGraph::Frame::EventQueue<Work, 64>;

		/** @brief From the game thread to the render thread. */
		Queue& Pending()
		{
			static Queue queue;
			return queue;
		}

		[[maybe_unused]] const bool g_updateHolders = Snapshot::Holders::Register({ .name = "WaterEffects.Updates",
			.bound = Snapshot::Holders::Bound::Process,
			.side = Snapshot::Holders::Side::Any,
			.count = [] { return Snapshot::Holders::Count{ .items = Pending().Count() }; },
			.limit = "the updates since the last world frame",
			.varies = "how many updates ran since the last world frame",
			.holds = "a water update's faces and displacement steps, for the render side to draw" });

		/**
		* @brief The reflection faces updates asked for and no frame has drawn yet. A slow frame has several updates behind it and would draw all
		* six faces, which makes it slower still. So a frame draws no more faces than one update asks for, the longest-waiting first. Render thread.
		*/
		class FaceQueue
		{
		public:
			/** @brief The cube is cleared: no face has contents. */
			void Reset()
			{
				waiting = {};
				filled = 0;
			}

			/** @brief A face that already waits keeps its turn. */
			void Add(std::span<const Face> a_faces)
			{
				for (const auto& face : a_faces) {
					auto& entry = waiting[face.face];
					if (!entry.face)
						entry.since = ++turn;
					entry.face = face;
				}
			}

			/** @brief The longest-waiting faces, and every one the cube has no contents for. They wait until Settle. a_most is the most faces
			*  one of the frame's updates asked for; 0 keeps the last count. */
			std::vector<Face> Next(std::size_t a_most)
			{
				if (a_most)
					most = a_most;
				std::vector<const Waiting*> order;
				for (const auto& entry : waiting)
					if (entry.face)
						order.push_back(&entry);
				std::ranges::sort(order, {}, &Waiting::since);
				std::vector<Face> next;
				for (const auto* entry : order) {
					if (next.size() >= most && (filled >> entry->face->face & 1u))
						continue;
					next.push_back(*entry->face);
				}
				return next;
			}

			/** @brief What became of the faces Next gave, a bit per face. A drawn or refused face waits no more. The others go behind the
			*  rest, so one that keeps failing holds up no other. */
			void Settle(std::span<const Face> a_faces, std::uint32_t a_drawn, std::uint32_t a_refused)
			{
				filled |= a_drawn;
				for (const auto& face : a_faces) {
					auto& entry = waiting[face.face];
					if ((a_drawn | a_refused) >> face.face & 1u)
						entry.face.reset();
					else
						entry.since = ++turn;
				}
			}

		private:
			struct Waiting
			{
				std::optional<Face> face;
				std::uint64_t since = 0;
			};
			std::array<Waiting, 6> waiting{};
			std::uint64_t turn = 0;
			std::size_t most = 0;
			std::uint32_t filled = 0;  // a bit per face drawn since the last clear
		};
		FaceQueue g_faces;

		struct Stats
		{
			std::atomic<std::uint64_t> updates = 0, early = 0, faces = 0, steps = 0, ripples = 0, masks = 0, drawnFaces = 0, rendered = 0;
		};
		Stats g_counts;

		/**
		* @brief The water test inside TESWaterSystem::Update (SE 31398, AE 32189): a shape is visible when it is not hidden and its bound is
		* within the far distance of the snapshot camera's eye. The view direction is not tested, because the render side draws with its own
		* camera, nor are portals, multibound shapes and occluders. In an exterior the engine only takes shapes under a BSMultiBoundNode and
		* tests that node; so does this.
		*/
		struct WaterVisible
		{
			static bool thunk([[maybe_unused]] RE::TESWaterSystem* a_system, void* a_object, [[maybe_unused]] void* a_eye, [[maybe_unused]] void* a_culler)
			{
				auto* shape = Field<RE::NiAVObject*>(a_object, 0x20);
				if (!shape || shape->GetFlags().any(RE::NiAVObject::Flag::kHidden) || !haveEye)
					return false;
				auto* tes = RE::TES::GetSingleton();
				const RE::NiAVObject* tested = shape;
				if (tes && !tes->interiorCell) {
					auto* parent = shape->parent;
					if (!parent || !netimmerse_cast<RE::BSMultiBoundNode*>(parent))
						return false;
					tested = parent;
				}
				const auto& bound = tested->worldBound;
				const float reach = farDistance + bound.radius;
				return bound.center.GetSquaredDistance(eye) <= reach * reach;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Records the face render TESWaterReflections::Update calls (BSCubeMapCamera vfunc 0x35). */
		void RecordFace(RE::NiCamera* a_camera, std::uint32_t a_faces, bool a_silhouettes, bool a_clearRoots, bool a_noSky)
		{
			if (!building)
				RenderGraph::Fatal("native water effects", "TESWaterReflections::Update ran outside the capture's water update");
			if (!a_camera)
				return;
			namespace ReflectionFaces = DCLF::Features::Reflection::ReflectionFaces;
			auto& data = a_camera->GetRuntimeData2();
			for (std::uint32_t f = 0; f < 6; ++f) {
				if (!((a_faces >> f) & 1))
					continue;
				Face face{ .face = f,
					.translate = a_camera->local.translate,
					.scale = a_camera->local.scale,
					.frustum = data.viewFrustum,
					.plain = !a_silhouettes && !a_noSky,
					.noSky = !a_silhouettes && a_noSky,
					.lodRoots = ReflectionFaces::UpdateLodRoots(),
					.clear = ReflectionFaces::FaceClearColour() };
				std::memcpy(face.port.data(), &data.port, sizeof(face.port));
				building->faces.push_back(face);
				g_counts.faces.fetch_add(1, std::memory_order_relaxed);
			}
			// As the face render does after an update's last face.
			if (a_clearRoots)
				ReflectionFaces::ReleaseRoots(a_camera);
		}

		/** @brief The exterior reflection CS adds, when the water update recorded no face. */
		void UpdateExterior(Work& a_work, const Snapshot::FrameSnapshot& a_snapshot)
		{
			if (!a_work.faces.empty())
				return;
			building = &a_work;
			DCLF::Features::Reflection::ReflectionFaces::UpdateExterior(a_snapshot.menus.map);
			building = nullptr;
		}

		/** @brief Whether the cell or worldspace changed since the last call. Game thread. */
		bool SceneChanged()
		{
			const auto tes = CS_ENGINE_READ(TES, RE::TES::GetSingleton());
			if (!tes)
				return false;

			const auto interiorCell = tes->interiorCell;
			const auto worldSpace = interiorCell ? nullptr : tes->GetRuntimeData2().worldSpace;
			static const RE::TESObjectCELL* previousInteriorCell = nullptr;
			static const RE::TESWorldSpace* previousWorldSpace = nullptr;
			static bool initialized = false;
			if (initialized && interiorCell == previousInteriorCell && worldSpace == previousWorldSpace)
				return false;
			previousInteriorCell = interiorCell;
			previousWorldSpace = worldSpace;
			initialized = true;
			return true;
		}

		/** @brief The ripple queue's positions: TESWaterSystem::AddRipple appends, the effect drains. */
		using RippleArray = RE::BSTArray<std::array<float, 2>>;

		/** @brief The engine's CreateTriShape for a quad of four corners, with texture coordinates or null. */
		RE::BSTriShape* MakeQuad(const std::uint16_t (&a_indices)[6], const float* a_corners, const float* a_coordinates)
		{
			using Create = RE::BSTriShape* (*)(std::uint32_t, const std::uint16_t*, std::uint32_t, const float*, const float*, void*, void*, void*, void*, void*, void*,
				void*, void*, void*, void*);
			static REL::Relocation<Create> create{ REL::RelocationID(75659, 77465) };
			return create(2, a_indices, 4, a_corners, a_coordinates, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
		}

		/** @brief The effect's quad for the ripples (+0x90), made on its first ripple as the effect makes it. */
		const void* RippleGeometry(void* a_effect)
		{
			auto& geometry = Field<RE::NiPointer<RE::BSTriShape>>(a_effect, 0x90);
			if (geometry)
				return geometry.get();
			// Four positions of three floats and four texture coordinates, from the engine's constants.
			float positions[12]{}, coordinates[8]{};
			std::memcpy(positions, reinterpret_cast<const void*>(REL::RelocationID(305504, 255239).address()), 16);
			std::memcpy(positions + 4, reinterpret_cast<const void*>(REL::RelocationID(232867, 196212).address()), 16);
			std::memcpy(positions + 8, reinterpret_cast<const void*>(REL::RelocationID(305505, 255240).address()), 16);
			std::memcpy(coordinates, reinterpret_cast<const void*>(REL::RelocationID(229662, 186918).address()), 16);
			std::memcpy(coordinates + 4, reinterpret_cast<const void*>(REL::RelocationID(234794, 190027).address()), 16);
			auto* made = MakeQuad({ 0, 1, 2, 0, 2, 3 }, positions, coordinates);
			if (!made)
				RenderGraph::Fatal("native water effects", "the displacement effect's ripple quad could not be made");
			geometry.reset(made);
			made->name = "Partial Screen Trishape";
			return made;
		}

		/** @brief A sub-effect's param pixel constants, as the engine left them. */
		void ReadPixelIds(void* a_effect, std::uint32_t a_index, DisplacementStep& a_step)
		{
			auto* params = Field<void**>(a_effect, 0x30);
			auto* param = params ? static_cast<RE::ImageSpaceShaderParam*>(params[a_index]) : nullptr;
			if (!param || !param->pixelConstantGroup)
				RenderGraph::Fatal("native water effects", fmt::format("the displacement effect's sub-effect {} has no pixel constants", a_index));
			const auto count = param->pixelConstantGroupSize;
			if (count > a_step.ids.size())
				RenderGraph::Fatal("native water effects", fmt::format("the displacement effect's sub-effect {} has {} pixel constants, more than a step holds", a_index, count));
			a_step.count = count;
			for (std::uint32_t id = 0; id < count; ++id)
				std::memcpy(a_step.ids[id].data(), param->pixelConstantGroup + id * 4u, 16);
		}

		/** @brief As the param setter (SE 100198, AE 106905) does. */
		void SetId(DisplacementStep& a_step, std::uint32_t a_id, float a_x, float a_y = 0.0f, float a_z = 0.0f, float a_w = 0.0f)
		{
			if (a_id >= a_step.count)
				RenderGraph::Fatal("native water effects", fmt::format("a displacement step sets pixel constant {} of {}", a_id, a_step.count));
			a_step.ids[a_id] = { a_x, a_y, a_z, a_w };
		}

		/** @brief The ids of the texture offset and heightmap steps. */
		DisplacementStep QuadStep(void* a_effect, DisplacementStep::Kind a_kind, std::uint32_t a_index, float a_clock)
		{
			DisplacementStep step{ .kind = a_kind };
			ReadPixelIds(a_effect, a_index, step);
			const auto& blend = Global<float>(REL::RelocationID(528281, 415231));
			const auto* offset = &Global<float>(REL::RelocationID(528288, 415238));
			const auto* rain = &Global<float>(REL::RelocationID(528304, 415254));
			const auto* wading = &Global<float>(REL::RelocationID(528308, 415258));
			SetId(step, 0, a_clock);
			SetId(step, 1, blend);
			SetId(step, 2, offset[0], offset[1]);
			SetId(step, 4, rain[0], rain[1], rain[2], rain[3]);
			SetId(step, 5, wading[0], wading[1], wading[2], wading[3]);
			return step;
		}

		/**
		* @brief The effect's Render (SE 100799, AE 107582) without its draws: the texture offset step, a step per queued ripple, then a heightmap
		* step per 0.025 s of its clock. The render side swaps the displacement pair (Simulation), so the engine's indices of it stay.
		*/
		void PlanEffect(Displacement& a_out)
		{
			auto* manager = RE::ImageSpaceManager::GetSingleton();
			auto* effect = manager && manager->effects.size() > 0x1f ? static_cast<void*>(manager->effects[0x1f]) : nullptr;
			if (!effect)
				RenderGraph::Fatal("native water effects", "the ImageSpace manager has no water displacement effect");
			auto& rendering = Global<std::uint8_t>(REL::RelocationID(528282, 415232));
			auto& stepped = Global<std::uint8_t>(REL::RelocationID(528283, 415233));
			auto& rippleCount = Global<std::int32_t>(REL::RelocationID(528284, 415234));
			const float delta = Global<float>(REL::RelocationID(513214, 390954));
			auto& clock = Field<float>(effect, 0x98);
			auto& done = Field<float>(effect, 0x9c);
			auto& sum = Field<float>(effect, 0xa4);
			auto& step = Field<float>(effect, 0xa8);
			step = 0.025f;
			clock += delta;
			sum += clock;
			if (rendering) {
				a_out.steps.push_back(QuadStep(effect, DisplacementStep::Kind::TexOffset, 1, clock));
				rippleCount = 0;
				auto& positions = Global<RippleArray>(REL::RelocationID(528290, 415240));
				auto& previous = Global<RippleArray>(REL::RelocationID(528293, 415243));
				if (!positions.empty()) {
					a_out.rippleGeometry = RippleGeometry(effect);
					const float epsilon = Global<float>(REL::RelocationID(229955, 187051));
					const float c64 = Global<float>(REL::RelocationID(528299, 415249)), c74 = Global<float>(REL::RelocationID(528303, 415253));
					for (std::uint32_t i = 0; i < positions.size(); ++i) {
						const auto& a = positions[i];
						const auto& b = previous[i];
						const float dx = a[0] - b[0], dy = a[1] - b[1];
						float nx = b[1] - a[1], ny = 0.0f;
						const float length = std::sqrt(nx * nx + dx * dx);
						if (length <= epsilon) {
							nx = 0.0f;
						} else {
							nx /= length;
							ny = dx / length;
						}
						DisplacementStep ripple{ .kind = DisplacementStep::Kind::Ripple, .count = 2 };
						ripple.ids[0] = { dx, nx, b[0], c64 };
						ripple.ids[1] = { dy, ny, b[1], c74 };
						a_out.steps.push_back(ripple);
						++rippleCount;
						g_counts.ripples.fetch_add(1, std::memory_order_relaxed);
					}
					positions.clear();
					previous.clear();
				}
			}
			stepped = 0;
			while (step < clock - done) {
				done += step;
				if (rendering) {
					a_out.steps.push_back(QuadStep(effect, DisplacementStep::Kind::Heightmap, 4, clock));
					stepped = 1;
				}
			}
		}

		/** @brief TESWaterSystem::RenderDisplacement (SE 31385, AE 32176) without its draws. */
		struct RenderDisplacement
		{
			static void thunk(RE::TESWaterSystem* a_system)
			{
				if (!building)
					RenderGraph::Fatal("native water effects", "TESWaterSystem::RenderDisplacement ran outside the capture's water update");
				auto& idle = a_system->timeSinceLastRipplePlaced;
				auto& restart = a_system->ripplesActive;
				auto& stepped = Global<std::uint8_t>(REL::RelocationID(528283, 415233));
				if (Global<float>(REL::RelocationID(232794, 470027)) <= idle) {
					stepped = 0;
					restart = true;
					return;
				}
				auto& out = building->displacement;
				if (restart) {
					// The engine clears to its constant in every channel. ClearSimulation's shader writes 0.5.
					if (Global<float>(REL::RelocationID(230690, 187405)) != 0.5f)
						RenderGraph::Fatal("native water effects", "the displacement clear colour is not ClearSimulation's 0.5");
					out.clear = true;
					restart = 0;
				}
				auto& rendering = Global<std::uint8_t>(REL::RelocationID(528282, 415232));
				rendering = 1;
				std::memcpy(&Global<float>(REL::RelocationID(528308, 415258)), reinterpret_cast<const void*>(REL::RelocationID(255829, 204903).address()), 16);
				// The wading actors' ripples: each one's current and previous position.
				auto& positions = Global<RippleArray>(REL::RelocationID(528290, 415240));
				auto& previous = Global<RippleArray>(REL::RelocationID(528293, 415243));
				for (const auto& item : a_system->wadingWaterData) {
					const auto* data = reinterpret_cast<const std::array<float, 2>*>(item.second);
					if (!data)
						continue;
					positions.push_back(data[0]);
					previous.push_back(data[1]);
				}
				if (positions.empty())
					idle += Global<float>(REL::RelocationID(513214, 390954));
				else
					idle = 0.0f;
				PlanEffect(out);
				g_counts.steps.fetch_add(out.steps.size(), std::memory_order_relaxed);
				rendering = 0;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		std::atomic<std::size_t> g_heldQuads{ 0 };

		/** @brief A reference any thread may let go of: the last one goes to the engine lane. Game thread. */
		std::shared_ptr<RE::NiAVObject> HoldQuad(const RE::NiPointer<RE::NiAVObject>& a_quad)
		{
			g_heldQuads.fetch_add(1, std::memory_order_relaxed);
			a_quad->IncRefCount();
			return { a_quad.get(), [](RE::NiAVObject* a_held) {
						RE::NiPointer<RE::NiRefObject> reference(a_held);
						a_held->DecRefCount();
						Snapshot::Retire::Release(std::move(reference));
						g_heldQuads.fetch_sub(1, std::memory_order_relaxed);
					} };
		}

		[[maybe_unused]] const bool g_quadHolders = Snapshot::Holders::Register({ .name = "WaterEffects.MaskQuads",
			.bound = Snapshot::Holders::Bound::Process,
			.side = Snapshot::Holders::Side::Any,
			.count = [] { return Snapshot::Holders::Count{ .items = g_heldQuads.load(std::memory_order_relaxed) }; },
			.limit = "one per update waiting for a render, one per frame on the GPU and the newest drawn",
			.varies = "the camera's height over the water",
			.holds = "the underwater mask's quad, for the render side to draw" });

		/**
		* @brief In place of the mask render that TESWaterSystem::RenderUnderwaterMask calls (SE 100555 at 31417 +0x5CB, AE 107290 at 32225
		* +0x56E): makes the effect's quad (+0x10) from the waterline rows as the render does, and records it for the render side. Returns the
		* render's result: a_pass, or a_drawn once drawn.
		*/
		struct UnderwaterMaskRender
		{
			static std::uint32_t thunk(void** a_effect, std::uint32_t a_pass, std::uint32_t a_drawn)
			{
				if (!building)
					RenderGraph::Fatal("native water effects", "the underwater mask render ran outside the capture's water update");
				if (!a_effect || !*reinterpret_cast<const bool*>(a_effect + 1))
					return a_pass;
				// Four corners at a 0x10 stride.
				const auto* rows = reinterpret_cast<const float*>(REL::RelocationID(528137, 415082).address());
				std::array<float, 12> corners{};
				for (std::uint32_t i = 0; i < 4; ++i)
					std::memcpy(&corners[i * 3], rows + i * 4, sizeof(float) * 3);
				auto* quad = MakeQuad({ 0, 1, 2, 2, 1, 3 }, corners.data(), nullptr);
				if (!quad)
					RenderGraph::Fatal("native water effects", "the underwater mask's quad could not be made");
				auto& held = *reinterpret_cast<RE::NiPointer<RE::NiAVObject>*>(a_effect + 2);
				held.reset(quad);
				quad->name = "Underwater Screen Splitter";
				building->mask = UnderwaterMask{ HoldQuad(held) };
				g_counts.masks.fetch_add(1, std::memory_order_relaxed);
				return a_drawn;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief The pop of BGSAutoWater's ring, as RenderWaterEffects inlines it: slots at +0, read index +0x800, tail +0x804, write index
		*  +0x808. */
		void* PopRing(std::byte* a_ring)
		{
			auto slot = [&](std::uint32_t a_index) -> void*& { return *reinterpret_cast<void**>(a_ring + (a_index & 0xff) * 8); };
			std::atomic_ref<std::uint32_t> read(*reinterpret_cast<std::uint32_t*>(a_ring + 0x800));
			std::atomic_ref<std::uint32_t> tail(*reinterpret_cast<std::uint32_t*>(a_ring + 0x804));
			std::atomic_ref<std::uint32_t> write(*reinterpret_cast<std::uint32_t*>(a_ring + 0x808));
			for (auto r = read.load(); r != write.load(); r = read.load()) {
				auto expected = r;
				if (!read.compare_exchange_strong(expected, r + 1))
					continue;
				void* entry = std::exchange(slot(r), nullptr);
				// The tail follows over emptied slots, as far as the read index.
				for (auto t = tail.load(); slot(t) == nullptr && t != read.load();) {
					auto seen = t;
					if (!tail.compare_exchange_strong(seen, t + 1))
						break;
					t = tail.load();
				}
				return entry;
			}
			return nullptr;
		}

		/** @brief Whether a pending entry's flow texture is loaded: its holder's state (+0xC) is 3 or 4. */
		bool EntryLoaded(void* a_entry)
		{
			auto* holder = Field<void*>(a_entry, 0);
			if (!holder)
				return false;
			const auto state = Field<std::uint32_t>(holder, 0xC);
			return (((state & 0x70000000u) + 0xd0000000u) & 0xefffffffu) == 0;
		}

		/**
		* @brief BGSAutoWater asks for copies into the engine's flow map, which no draw reads. A loaded entry of its pending ring (+0x1008) goes
		* back to the free pool (+0x1818), an unloaded one waits.
		*/
		void DrainFlowRing()
		{
			auto* water = *reinterpret_cast<std::byte**>(REL::RelocationID(514289, 400449).address());
			if (!water)
				return;
			using Push = std::uint32_t (*)(void*, void*);
			static REL::Relocation<Push> push{ REL::RelocationID(31245, 32047) };
			auto* ring = water + 0x1008;
			const auto readIndex = *reinterpret_cast<const std::uint32_t*>(ring + 0x800) & 0xff;
			const auto writeIndex = *reinterpret_cast<const std::uint32_t*>(ring + 0x808) & 0xff;
			const auto count = writeIndex >= readIndex ? writeIndex - readIndex : writeIndex - readIndex + 0x100;
			for (std::uint32_t i = 0; i < count; ++i) {
				void* entry = PopRing(ring);
				if (!entry)
					break;
				push(EntryLoaded(entry) ? water + 0x1818 : ring, entry);
			}
		}

		/** @brief In place of an engine call CS does itself. */
		struct SkipCall
		{
			static void thunk() {}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief TESWaterReflections::Update records its faces and leaves the renderer's clear colour alone. */
		void PatchReflectionUpdate()
		{
			const auto update = REL::RelocationID(31373, 32160).address();
			const auto face = update + REL::Relocate(0x484, 0x459);
			RequireBytes("TESWaterReflections::Update's face render call", face, { 0xFF, 0x90, 0xA8, 0x01, 0x00, 0x00 });
			SKSE::GetTrampoline().write_call<6>(face, reinterpret_cast<std::uintptr_t>(&RecordFace));
			ReplaceCall<SkipCall>("TESWaterReflections::Update's clear colour call", update + REL::Relocate(0x339, 0x32D), REL::RelocationID(75463, 77249));
			ReplaceCall<SkipCall>("TESWaterReflections::Update's clear colour call", update + REL::Relocate(0x4D5, 0x493), REL::RelocationID(75464, 77250));
		}
	}

	void InstallHooks()
	{
		ReplaceCall<SkipCall>("Main::Draw's call of Main::RenderWaterEffects", REL::RelocationID(35560, 36559).address() + 0x172, REL::RelocationID(35561, 36560));
		const auto update = WaterUpdateId().address();
		ReplaceCall<WaterVisible>("TESWaterSystem::Update's water test", update + REL::Relocate(0x592, 0x8D3), REL::RelocationID(31398, 32189));
		ReplaceCall<RenderDisplacement>("TESWaterSystem::Update's RenderDisplacement call", update + REL::Relocate(0xA2D, 0xE04), REL::RelocationID(31385, 32176));
		const REL::RelocationID maskRender(100555, 107290);
		ReplaceCall<UnderwaterMaskRender>("TESWaterSystem::RenderUnderwaterMask's mask render",
			REL::RelocationID(31417, 32225).address() + REL::Relocate(0x5CB, 0x56E), maskRender);
		PatchReflectionUpdate();
		installed = true;
		logger::info(
			"[ORG native] water effects: Main::Draw does not call RenderWaterEffects or SetupSunAndSky's engine function; the capture runs their game "
			"halves (the water update with its faces recorded, RenderDisplacement ported, an eye-distance water test) and CS draws the water work");
	}

	void Displacement::Append(Displacement&& a_newer)
	{
		if (a_newer.clear) {
			*this = std::move(a_newer);
			return;
		}
		if (a_newer.rippleGeometry)
			rippleGeometry = a_newer.rippleGeometry;
		steps.insert(steps.end(), std::make_move_iterator(a_newer.steps.begin()), std::make_move_iterator(a_newer.steps.end()));
	}

	void Simulation::TakeBackLost()
	{
		auto lost = staged.Lost();
		if (!lost)
			return;
		newest = lost->newest;
		lost->taken.Append(std::move(waiting));
		waiting = std::move(lost->taken);
	}

	std::int32_t DisplacementTarget()
	{
		return displacementTarget.load(std::memory_order_acquire);
	}

	bool Owns()
	{
		return installed;
	}

	void SetupSunAndSky()
	{
		if (!installed)
			return;
		using Fn = std::uint64_t (*)(RE::Main*);
		static REL::Relocation<Fn> setup{ REL::RelocationID(35562, 36561) };
		sunAndSky = setup(RE::Main::GetSingleton());
	}

	std::uint64_t SunAndSkyResult()
	{
		return sunAndSky;
	}

	void ClearReflectionCube()
	{
		const auto renderer = CS_ENGINE_READ(Renderer, globals::game::renderer);
		const auto context = globals::d3d::context;
		if (!renderer || !context)
			return;

		auto& reflections = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];
		for (auto* rtv : reflections.cubeSideRTV)
			if (!rtv)
				return;

		const float clear[4]{};
		for (auto* rtv : reflections.cubeSideRTV)
			context->ClearRenderTargetView(RenderGraph::Engine::Tripwire::Unwrap(rtv), clear);
	}

	void Capture(const Snapshot::FrameSnapshot& a_snapshot)
	{
		if (!installed || a_snapshot.kind != Snapshot::FrameKind::World)
			return;
		auto* system = RE::TESWaterSystem::GetSingleton();
		auto* culler = *reinterpret_cast<std::byte**>(REL::RelocationID(528002, 414947).address());
		Work work;
		work.snapshot = a_snapshot.id;
		if (!system || !culler || !Field<void*>(culler, 0x18)) {
			// Every world snapshot has its work, or a repeat of this one would draw the mask of an older camera.
			Pending().Push(std::move(work));
			return;
		}
		work.clearCube = SceneChanged();
		g_counts.updates.fetch_add(1, std::memory_order_relaxed);
		auto* ui = RE::UI::GetSingleton();
		auto* strings = RE::InterfaceStrings::GetSingleton();
		auto* tes = RE::TES::GetSingleton();
		const bool map = ui && strings && ui->IsMenuOpen(strings->mapMenu);
		const bool waterOff = (Global<std::uint32_t>(REL::RelocationID(514793, 400942)) >> 11) & 1;
		const bool dry = tes && tes->interiorCell && !tes->interiorCell->cellFlags.all(RE::TESObjectCELL::Flag::kHasWater);
		const bool effectsOn = Global<bool>(REL::RelocationID(508354, 379982));
		if (effectsOn && !map && (waterOff || dry)) {
			// The engine's early-out: its resets, with the water shapes hidden and the underwater effects off.
			Global<std::int32_t>(REL::RelocationID(513267, 391008)) = 0;
			system->unk010 = 0;
			system->playerUnderwater = false;
			static REL::Relocation<void (*)(RE::TESWaterSystem*)> hideShapes{ REL::RelocationID(31412, 32219) };
			static REL::Relocation<void (*)(RE::TESWaterSystem*)> underwaterOff{ REL::RelocationID(31408, 32215) };
			hideShapes(system);
			underwaterOff(system);
			g_counts.early.fetch_add(1, std::memory_order_relaxed);
		} else if (effectsOn) {
			// The water test uses the game camera, as the engine's update does.
			const auto& view = Snapshot::GameCameraAccess::Main(a_snapshot);
			haveEye = view.valid;
			eye = view.position;
			farDistance = view.frustum.fFar;
			auto* state = reinterpret_cast<std::uint8_t*>(&RE::BSShaderManager::State::GetSingleton());
			const auto previous = std::exchange(state[0x219], std::uint8_t{ 1 });
			building = &work;
			static REL::Relocation<void (*)(RE::TESWaterSystem*, void*)> update{ WaterUpdateId() };
			update(system, culler);
			building = nullptr;
			state[0x219] = previous;
			DrainFlowRing();
		}
		UpdateExterior(work, a_snapshot);
		Pending().Push(std::move(work));
	}

	void Render()
	{
		if (!installed)
			return;
		const auto& snapshot = Snapshot::Current();
		if (!snapshot)
			return;
		// Updates newer than the frame's snapshot wait for the frame that draws theirs.
		static auto& s_arrived = *new std::vector<Work>;  // never destroyed: the process's end may not free the engine's textures
		Pending().Drain([](Work&& a_work) { s_arrived.push_back(std::move(a_work)); });
		const auto newer = std::ranges::find_if(s_arrived, [&](const Work& a_work) { return a_work.snapshot > snapshot->id; });
		std::vector<Work> ready(std::make_move_iterator(s_arrived.begin()), std::make_move_iterator(newer));
		s_arrived.erase(s_arrived.begin(), newer);
		static Simulation s_simulation;
		static auto& s_mask = *new Work;  // the newest update's mask alone; never destroyed, as above
		const auto stage = [&](const Work& a_work) {
			ImageSpace::StageNativeWater(a_work, s_simulation);
			displacementTarget.store(s_simulation.newest, std::memory_order_release);
		};
		if (ready.empty()) {
			// A repeat draws the mask again, since the post chain cleared it. So does a menu's frozen background, which runs no water update.
			static const Work s_nothing{};
			const bool again = Snapshot::Render().repeat || snapshot->kind == Snapshot::FrameKind::MenuOverWorld;
			stage(again ? s_mask : s_nothing);
			return;
		}
		g_counts.rendered.fetch_add(1, std::memory_order_relaxed);
		// Several updates since the last render point: the faces FaceQueue picks, every displacement step in order, and the newest
		// update's mask, which holds for its camera only.
		Work merged;
		std::size_t mostFaces = 0;
		for (auto& work : ready) {
			if (work.clearCube) {
				merged.clearCube = true;
				g_faces.Reset();
			}
			g_faces.Add(work.faces);
			mostFaces = std::max(mostFaces, work.faces.size());
			s_simulation.waiting.Append(std::move(work.displacement));
			merged.mask = std::move(work.mask);
		}
		if (merged.clearCube)
			ClearReflectionCube();
		merged.faces = g_faces.Next(mostFaces);
		if (!merged.faces.empty()) {
			const auto result = DCLF::Features::Reflection::ReflectionFaces::DrawRecorded(merged.faces);
			g_faces.Settle(merged.faces, result.drawn, result.refused);
			g_counts.drawnFaces.fetch_add(std::popcount(result.drawn), std::memory_order_relaxed);
		}
		stage(merged);
		s_mask.mask = std::move(merged.mask);
	}

	std::string TakeStatsLine()
	{
		if (!installed)
			return {};
		auto& c = g_counts;
		return fmt::format(
			"[ORG native] water effects: {} water updates on the game thread ({} early-outs), {} faces recorded, {} displacement steps ({} ripples), "
			"{} underwater masks; {} render points, {} faces drawn",
			c.updates.exchange(0), c.early.exchange(0), c.faces.exchange(0), c.steps.exchange(0), c.ripples.exchange(0), c.masks.exchange(0),
			c.rendered.exchange(0),
			c.drawnFaces.exchange(0));
	}
}
