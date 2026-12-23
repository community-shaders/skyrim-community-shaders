// Native's SetupSunAndSky and RenderWaterEffects: the game halves on the game thread, the water draws at CS's point. See WaterEffects.h.

#include "RenderGraph/Native/WaterEffects.h"

#include "EngineFixes/WaterReflectionCubemapFix.h"
#include "Features/DrawcallLimitFix/Features/Reflection/ReflectionFaces.h"
#include "Features/DrawcallLimitFix/Features/Water/Diagnostics/WaterTrace.h"
#include "EnginePorts/CodeCheck.h"
#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "RenderGraph/Native/EngineAccess.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Fatal.h"
#include "Snapshot/GameCamera.h"
#include "Snapshot/Publication.h"
#include "Snapshot/Retire.h"
#include "Utils/Runtime.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <deque>
#include <iterator>
#include <mutex>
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

		/**
		* @brief A call CS's thunk replaces: the engine's a_target, or another plugin's hook, which then does not run (logged once).
		* Fatal otherwise.
		*/
		void RequireReplacedCall(const char* a_what, std::uintptr_t a_site, std::uintptr_t a_target)
		{
			CodeCheck::RequireSkippingCall(kArea, a_what, a_site, a_target, "in native mode");
		}

		/** @brief Fatal unless a_site holds a_bytes: the patches below assume the engine's own code. */
		void RequireBytes(const char* a_what, std::uintptr_t a_site, std::initializer_list<std::uint8_t> a_bytes)
		{
			const auto* bytes = reinterpret_cast<const std::uint8_t*>(a_site);
			std::size_t i = 0;
			for (const auto expected : a_bytes)
				if (bytes[i++] != expected)
					RenderGraph::Fatal("native water effects", fmt::format("{} at {:#x} is not the engine's code; another plugin may have patched it", a_what, a_site));
		}

		// Engine functions and data (AE 1.6.1170, SE 1.5.97).
		REL::RelocationID SetupSunAndSkyId() { return REL::RelocationID(35562, 36561); }
		REL::RelocationID WaterUpdateId() { return REL::RelocationID(31383, 32174); }
		REL::RelocationID ReflectionUpdateId() { return REL::RelocationID(31373, 32160); }

		bool installed = false;
		std::uint64_t sunAndSky = 0;
		std::atomic<std::int32_t> displacementTarget{ Simulation{}.newest };  // Simulation::newest, for the water draws' recorders

		// Game thread: the update being captured, and the eye and far distance its water test uses.
		Work* building = nullptr;
		RE::NiPoint3 eye{};
		float farDistance = 0.0f;
		bool haveEye = false;

		struct Queue
		{
			std::mutex mutex;
			std::deque<Work> items;
		};

		Queue& Pending()
		{
			static Queue queue;
			return queue;
		}

		/** @brief The most updates the queue holds: past it, the oldest folds into the next, keeping its displacement steps, flow copies and clears. */
		constexpr std::size_t kMaxPending = 64;

		void Push(Work&& a_work)
		{
			std::scoped_lock lock(Pending().mutex);
			auto& items = Pending().items;
			items.push_back(std::move(a_work));
			if (items.size() <= kMaxPending)
				return;
			auto oldest = std::move(items.front());
			items.pop_front();
			auto& next = items.front();
			oldest.displacement.Append(std::move(next.displacement));
			next.displacement = std::move(oldest.displacement);
			next.copies.insert(next.copies.begin(), std::make_move_iterator(oldest.copies.begin()), std::make_move_iterator(oldest.copies.end()));
			next.clearCube |= oldest.clearCube;
		}

		/**
		* @brief The reflection faces updates asked for and no frame has drawn yet. Render thread.
		*
		* An update asks for two faces, and all six under a menu. Several updates can come between two rendered frames, so a slow
		* frame would draw all six every time and be slower still. A frame draws no more faces than one update asks for, the
		* longest-waiting first, each as the newest update placed it.
		*/
		class FaceQueue
		{
		public:
			/** @brief The cube is cleared: what waits belongs to the old scene, and no face has contents. */
			void Reset()
			{
				waiting = {};
				filled = 0;
			}

			/** @brief Adds an update's faces. A face that already waits keeps its turn. */
			void Add(std::span<const Face> a_faces)
			{
				for (const auto& face : a_faces) {
					auto& entry = waiting[face.face];
					if (!entry.face)
						entry.since = ++turn;
					entry.face = face;
				}
			}

			/**
			* @brief The faces to draw this frame: the longest-waiting, and every one the cube has no contents for. They wait until Settle.
			* @param a_most The most faces one of the frame's updates asked for. 0 keeps the last count, so waiting faces are still drawn.
			*/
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

			/**
			* @brief What became of the faces Next gave. A drawn face has contents and waits no more, nor does one CS never draws (a_refused). The
			* others wait on, behind the rest, so one that keeps failing holds up no other. Both masks have a bit per face.
			*/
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

		FaceQueue& Faces()
		{
			static FaceQueue queue;
			return queue;
		}

		struct Stats
		{
			std::atomic<std::uint64_t> updates = 0, early = 0, faces = 0, steps = 0, ripples = 0, copies = 0, masks = 0, drawnFaces = 0, rendered = 0;
		};

		Stats& Counts()
		{
			static Stats stats;
			return stats;
		}

		/**
		* @brief The water test inside TESWaterSystem::Update (SE 31398, AE 32189), without the engine's cull: a water object is visible
		* when its shape is not hidden and its bound is within the snapshot camera's far distance of its eye. There is no view direction
		* test: the render side draws with its own camera (late look, the presentation blend), and the reflection faces the update
		* records do not depend on the direction. In an exterior the engine only takes shapes under a BSMultiBoundNode and tests that
		* node; so does this. The portal, multibound-shape and occluder tests are not repeated: a water object the
		* engine's cull hid now counts as visible, never the reverse.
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

		/** @brief The face render TESWaterReflections::Update calls (BSCubeMapCamera vfunc 0x35): recorded, not drawn. */
		void RecordFace(RE::NiCamera* a_camera, std::uint32_t a_faces, bool a_silhouettes, bool a_clearRoots, bool a_noSky)
		{
			if (!building)
				RenderGraph::Fatal("native water effects", "TESWaterReflections::Update ran outside the capture's water update");
			if (a_camera) {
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
						.lodRoots = DCLF::Features::Reflection::ReflectionFaces::UpdateLodRoots(),
						.clear = DCLF::Features::Reflection::ReflectionFaces::FaceClearColour() };
					std::memcpy(face.port.data(), &data.port, sizeof(face.port));
					building->faces.push_back(face);
					Counts().faces.fetch_add(1, std::memory_order_relaxed);
				}
				// The face render releases the cube camera's roots after an update's last face.
				if (a_clearRoots)
					DCLF::Features::Reflection::ReflectionFaces::ReleaseRoots(a_camera);
			}
		}

		/** @brief CS's exterior reflection when the water update recorded no face (Water Reflection Cubemap Fix). Its faces are recorded too. */
		void UpdateExterior(Work& a_work, const Snapshot::FrameSnapshot& a_snapshot)
		{
			if (!a_work.faces.empty())
				return;
			building = &a_work;
			WaterReflectionCubemapFix::RenderExteriorCubemap(a_snapshot.menus.map);
			building = nullptr;
		}

		// TESWaterSystem::RenderDisplacement and ImageSpaceEffectWaterDisplacement's Render (SE 0x141303da0, AE 0x1414ef370).

		/** @brief The ripple queue arrays: current and previous positions (TESWaterSystem::AddRipple appends; the effect drains). */
		using RippleArray = RE::BSTArray<std::array<float, 2>>;

		/** @brief The effect's quad for the ripples (+0x90), made as the effect makes it on its first ripple: 2 triangles, 4 vertices. */
		const void* RippleGeometry(void* a_effect)
		{
			auto& geometry = Field<RE::NiPointer<RE::BSTriShape>>(a_effect, 0x90);
			if (geometry)
				return geometry.get();
			using Create = RE::BSTriShape* (*)(std::uint32_t, const std::uint16_t*, std::uint32_t, const float*, const float*, void*, void*, void*, void*, void*, void*,
				void*, void*, void*, void*);
			static REL::Relocation<Create> create{ REL::RelocationID(75659, 77465) };
			constexpr std::uint16_t kIndices[6]{ 0, 1, 2, 0, 2, 3 };
			// Four positions (three floats each) and four texture coordinates, from the engine's constants.
			float positions[12]{}, coordinates[8]{};
			std::memcpy(positions, reinterpret_cast<const void*>(REL::RelocationID(305504, 255239).address()), 16);
			std::memcpy(positions + 4, reinterpret_cast<const void*>(REL::RelocationID(232867, 196212).address()), 16);
			std::memcpy(positions + 8, reinterpret_cast<const void*>(REL::RelocationID(305505, 255240).address()), 16);
			std::memcpy(coordinates, reinterpret_cast<const void*>(REL::RelocationID(229662, 186918).address()), 16);
			std::memcpy(coordinates + 4, reinterpret_cast<const void*>(REL::RelocationID(234794, 190027).address()), 16);
			auto* made = create(2, kIndices, 4, positions, coordinates, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
			if (!made)
				RenderGraph::Fatal("native water effects", "the displacement effect's ripple quad could not be made");
			geometry.reset(made);
			made->name = "Partial Screen Trishape";
			return made;
		}

		/** @brief The sub-effect a_index's param pixel constants (+0x40), a_count float4s, as the engine left them. */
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

		/** @brief Sets a_id to (x, y, z, w), as the param setter (SE 0x1412d66f0, AE 0x1414bed50) does. */
		void SetId(DisplacementStep& a_step, std::uint32_t a_id, float a_x, float a_y = 0.0f, float a_z = 0.0f, float a_w = 0.0f)
		{
			if (a_id >= a_step.count)
				RenderGraph::Fatal("native water effects", fmt::format("a displacement step sets pixel constant {} of {}", a_id, a_step.count));
			a_step.ids[a_id] = { a_x, a_y, a_z, a_w };
		}

		/** @brief The texture offset and heightmap steps' ids: the clock, the blend, the mesh offset, the rain and wading values. */
		DisplacementStep QuadStep(void* a_effect, DisplacementStep::Kind a_kind, std::uint32_t a_index, float a_clock)
		{
			DisplacementStep step{ .kind = a_kind };
			ReadPixelIds(a_effect, a_index, step);
			const auto& blend = Global<float>(528281, 415231);
			const auto* offset = &Global<float>(528288, 415238);
			const auto* rain = &Global<float>(528304, 415254);
			const auto* wading = &Global<float>(528308, 415258);
			SetId(step, 0, a_clock);
			SetId(step, 1, blend);
			SetId(step, 2, offset[0], offset[1]);
			SetId(step, 4, rain[0], rain[1], rain[2], rain[3]);
			SetId(step, 5, wading[0], wading[1], wading[2], wading[3]);
			return step;
		}

		/**
		* @brief The effect's Render without its draws: the texture offset step, a ripple per queued ripple (the queue is drained), then a
		* heightmap step per 0.025 s of its clock. The render side swaps the displacement pair as it draws them (Simulation), so the
		* engine's indices of the pair stay as they are.
		*/
		void PlanEffect(Displacement& a_out)
		{
			auto* manager = RE::ImageSpaceManager::GetSingleton();
			auto* effect = manager && manager->effects.size() > 0x1f ? static_cast<void*>(manager->effects[0x1f]) : nullptr;
			if (!effect)
				RenderGraph::Fatal("native water effects", "the ImageSpace manager has no water displacement effect");
			auto& rendering = Global<std::uint8_t>(528282, 415232);
			auto& stepped = Global<std::uint8_t>(528283, 415233);
			auto& rippleCount = Global<std::int32_t>(528284, 415234);
			const float delta = Global<float>(513214, 390954);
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
				auto& positions = Global<RippleArray>(528290, 415240);
				auto& previous = Global<RippleArray>(528293, 415243);
				if (!positions.empty()) {
					a_out.rippleGeometry = RippleGeometry(effect);
					const float epsilon = Global<float>(229955, 187051);
					const float c64 = Global<float>(528299, 415249), c74 = Global<float>(528303, 415253);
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
						Counts().ripples.fetch_add(1, std::memory_order_relaxed);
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

		/** @brief TESWaterSystem::RenderDisplacement (SE 31385, AE 32176) without its draws, in place of its call in the update. */
		struct RenderDisplacement
		{
			static void thunk(RE::TESWaterSystem* a_system)
			{
				if (!building)
					RenderGraph::Fatal("native water effects", "TESWaterSystem::RenderDisplacement ran outside the capture's water update");
				auto& idle = a_system->timeSinceLastRipplePlaced;
				auto& restart = a_system->ripplesActive;
				auto& stepped = Global<std::uint8_t>(528283, 415233);
				if (Global<float>(232794, 470027) <= idle) {
					stepped = 0;
					restart = true;
					return;
				}
				auto& out = building->displacement;
				if (restart) {
					// The engine clears to its constant in every channel; CS draws ClearSimulation, whose shader writes 0.5.
					if (Global<float>(230690, 187405) != 0.5f)
						RenderGraph::Fatal("native water effects", "the displacement clear colour is not ClearSimulation's 0.5");
					out.clear = true;
					restart = 0;
				}
				auto& rendering = Global<std::uint8_t>(528282, 415232);
				rendering = 1;
				std::memcpy(&Global<float>(528308, 415258), reinterpret_cast<const void*>(REL::RelocationID(255829, 204903).address()), 16);
				// The wading actors' ripples join the queue: each one's current and previous position.
				auto& positions = Global<RippleArray>(528290, 415240);
				auto& previous = Global<RippleArray>(528293, 415243);
				for (const auto& item : a_system->wadingWaterData) {
					const auto* data = reinterpret_cast<const std::array<float, 2>*>(item.second);
					if (!data)
						continue;
					positions.push_back(data[0]);
					previous.push_back(data[1]);
				}
				if (positions.empty())
					idle += Global<float>(513214, 390954);
				else
					idle = 0.0f;
				PlanEffect(out);
				Counts().steps.fetch_add(out.steps.size(), std::memory_order_relaxed);
				rendering = 0;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		* @brief The mask render's call in TESWaterSystem::RenderUnderwaterMask (SE 100555 at 31417 +0x5CB, AE 107290 at 32225 +0x56E), in
		* place of the render: the effect (ImageSpace +0x208) makes its quad from the waterline rows RenderUnderwaterMask just wrote, as the
		* render does (BSGraphics::Utility::CreateTriShape, two triangles over four corners), and keeps it at +0x10; the quad is recorded
		* for the render side, which marks the mask drawn when it draws it (NativePost clears it after the depth of field's composite). The render's
		* target, depth and blend changes are the render side's. Returns the render's result: a_pass, or a_drawn once drawn.
		*/
		struct UnderwaterMaskRender
		{
			static std::uint32_t thunk(void** a_effect, std::uint32_t a_pass, std::uint32_t a_drawn)
			{
				if (!building)
					RenderGraph::Fatal("native water effects", "the underwater mask render ran outside the capture's water update");
				if (!a_effect || !*reinterpret_cast<const bool*>(a_effect + 1))
					return a_pass;
				// The rows: four corners at a 0x10 stride (SE 0x143233590, AE 415082).
				const auto* rows = REL::Module::IsAE() ? reinterpret_cast<const float*>(REL::ID(415082).address()) :
				                                         reinterpret_cast<const float*>(REL::Offset(0x3233590).address());
				std::array<float, 12> corners{};
				for (std::uint32_t i = 0; i < 4; ++i)
					std::memcpy(&corners[i * 3], rows + i * 4, sizeof(float) * 3);
				static constexpr std::array<std::uint16_t, 6> kIndices{ 0, 1, 2, 2, 1, 3 };
				auto* quad = createTriShape(2, kIndices.data(), 4, corners.data(), nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
					nullptr, nullptr);
				if (!quad)
					RenderGraph::Fatal("native water effects", "the underwater mask's quad could not be made");
				// The effect keeps its quad at +0x10, as the render does.
				auto& held = *reinterpret_cast<RE::NiPointer<RE::NiAVObject>*>(a_effect + 2);
				held.reset(quad);
				quad->name = "Underwater Screen Splitter";
				building->mask = UnderwaterMask{ held };
				Counts().masks.fetch_add(1, std::memory_order_relaxed);
				return a_drawn;
			}
			static inline REL::Relocation<decltype(thunk)> func;
			static inline RE::NiAVObject* (*createTriShape)(std::uint32_t, const std::uint16_t*, std::uint32_t, const float*, void*, void*, void*, void*, void*, void*,
				void*, void*, void*, void*, void*) = nullptr;
		};

		// Main::RenderWaterEffects' flow-map ring: BGSAutoWater's pending ring (+0x1008) and free pool (+0x1818).

		/** @brief The ring's pop, as RenderWaterEffects inlines it: slots at +0, read index +0x800, tail +0x804, write index +0x808. */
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

		/** @brief A pending entry's loaded flow texture holder (+0): loaded when its state (+0xC) is 3 or 4. */
		bool EntryLoaded(void* a_entry)
		{
			auto* holder = Field<void*>(a_entry, 0);
			if (!holder)
				return false;
			const auto state = Field<std::uint32_t>(holder, 0xC);
			return (((state & 0x70000000u) + 0xd0000000u) & 0xefffffffu) == 0;
		}

		/** @brief Whether the engine's flow copies are still in RenderWaterEffects (Unified Water removes them). */
		bool EngineFlowCopies()
		{
			const auto site = REL::RelocationID(35561, 36560).address() + REL::Relocate(0x202, 0x242);
			return *reinterpret_cast<const std::uint8_t*>(site) == 0xE8;
		}

		/** @brief Drains the pending ring: a loaded entry's copy is queued and the entry returns to the pool, an unloaded one waits. */
		void DrainFlowRing(Work& a_work)
		{
			auto* water = *reinterpret_cast<std::byte**>(REL::RelocationID(514289, 400449).address());
			if (!water)
				return;
			using Push = std::uint32_t (*)(void*, void*);
			static REL::Relocation<Push> push{ REL::RelocationID(31245, 32047) };
			static const bool copies = EngineFlowCopies();
			auto* ring = water + 0x1008;
			const auto readIndex = *reinterpret_cast<const std::uint32_t*>(ring + 0x800) & 0xff;
			const auto writeIndex = *reinterpret_cast<const std::uint32_t*>(ring + 0x808) & 0xff;
			const auto count = writeIndex >= readIndex ? writeIndex - readIndex : writeIndex - readIndex + 0x100;
			auto* flowMap = *reinterpret_cast<RE::NiSourceTexture**>(REL::RelocationID(527694, 414616).address());
			for (std::uint32_t i = 0; i < count; ++i) {
				void* entry = PopRing(ring);
				if (!entry)
					break;
				if (!EntryLoaded(entry)) {
					push(ring, entry);
					continue;
				}
				auto* texture = Field<RE::NiSourceTexture*>(Field<void*>(entry, 0), 0x28);
				if (copies && texture && flowMap) {
					auto* renderer = reinterpret_cast<std::byte*>(texture->rendererTexture);
					auto* view = renderer ? *reinterpret_cast<ID3D11ShaderResourceView**>(renderer + 0x10) : nullptr;
					if (view) {
						FlowCopy copy;
						copy.source.copy_from(view);
						copy.region = { Field<std::uint32_t>(entry, 0x14), Field<std::uint32_t>(entry, 0x8), Field<std::uint32_t>(entry, 0xc), Field<std::uint32_t>(entry, 0x10),
							Field<std::uint32_t>(entry, 0x18), Field<std::uint32_t>(entry, 0x1c), 0, 0 };
						a_work.copies.push_back(std::move(copy));
						Counts().copies.fetch_add(1, std::memory_order_relaxed);
					}
				}
				push(water + 0x1818, entry);
			}
		}

		/** @brief In place of an engine call the capture or the render side does instead: nothing. */
		struct SkipCall
		{
			static void thunk() {}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Main::Draw's call of Main::RenderWaterEffects (SE 35560, AE 36559 +0x172) does nothing. */
		void SkipEngineCall()
		{
			const auto at = REL::RelocationID(35560, 36559).address() + 0x172;
			RequireReplacedCall("Main::Draw's call of Main::RenderWaterEffects", at, REL::RelocationID(35561, 36560).address());
			stl::write_thunk_call<SkipCall>(at);
		}

		/** @brief TESWaterReflections::Update (SE 31373, AE 32160) records its faces and leaves the renderer's clear colour alone. */
		void PatchReflectionUpdate()
		{
			const auto update = ReflectionUpdateId().address();
			const auto face = update + REL::Relocate(0x484, 0x459);
			RequireBytes("TESWaterReflections::Update's face render call", face, { 0xFF, 0x90, 0xA8, 0x01, 0x00, 0x00 });
			SKSE::GetTrampoline().write_call<6>(face, reinterpret_cast<std::uintptr_t>(&RecordFace));
			for (const auto& [offset, id] : { std::pair{ REL::Relocate(0x339, 0x32D), REL::RelocationID(75463, 77249) }, std::pair{ REL::Relocate(0x4D5, 0x493), REL::RelocationID(75464, 77250) } }) {
				RequireReplacedCall("TESWaterReflections::Update's clear colour call", update + offset, id.address());
				stl::write_thunk_call<SkipCall>(update + offset);
			}
		}
	}

	void InstallHooks()
	{
		if (REL::Module::IsVR() || !DrivesFrame() || !Util::Runtime::Gate("native water effects", Util::Runtime::kAll))
			return;
		SkipEngineCall();
		const auto update = WaterUpdateId().address();
		const auto test = update + REL::Relocate(0x592, 0x8D3);
		RequireReplacedCall("TESWaterSystem::Update's water test", test, REL::RelocationID(31398, 32189).address());
		stl::write_thunk_call<WaterVisible>(test);
		const auto displacement = update + REL::Relocate(0xA2D, 0xE04);
		RequireReplacedCall("TESWaterSystem::Update's RenderDisplacement call", displacement, REL::RelocationID(31385, 32176).address());
		stl::write_thunk_call<RenderDisplacement>(displacement);
		{
			// The quad is made with BSGraphics::Utility::CreateTriShape (SE 75659, AE 77465), as the mask render does.
			UnderwaterMaskRender::createTriShape = reinterpret_cast<decltype(UnderwaterMaskRender::createTriShape)>(REL::RelocationID(75659, 77465).address());
			const auto render = REL::RelocationID(100555, 107290).address();
			const auto mask = REL::RelocationID(31417, 32225).address() + REL::Relocate(0x5CB, 0x56E);
			RequireReplacedCall("TESWaterSystem::RenderUnderwaterMask's mask render", mask, render);
			// The render does not run, so neither does another plugin's hook on its own CreateTriShape call (SE +0x22B, AE +0x22C).
			CodeCheck::NoteSkippedHook(kArea, "the underwater mask render's CreateTriShape call", render + REL::Relocate(0x22B, 0x22C), "in native mode", "does not run then");
			stl::write_thunk_call<UnderwaterMaskRender>(mask);
		}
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
		static REL::Relocation<Fn> setup{ SetupSunAndSkyId() };
		sunAndSky = setup(RE::Main::GetSingleton());
	}

	std::uint64_t SunAndSkyResult()
	{
		return sunAndSky;
	}

	void Capture(const Snapshot::FrameSnapshot& a_snapshot)
	{
		if (!installed || a_snapshot.kind != Snapshot::FrameKind::World)
			return;
		namespace Trace = DCLF::Features::Water::Trace;
		const auto trace = [&](Trace::Outcome a_outcome, std::size_t a_steps = 0) { Trace::AfterUpdate(a_snapshot.id, a_snapshot.gameTime, a_outcome, a_steps); };
		Trace::BeforeUpdate();
		auto* system = RE::TESWaterSystem::GetSingleton();
		auto* culler = *reinterpret_cast<std::byte**>(REL::RelocationID(528002, 414947).address());
		if (!system || !culler || !Field<void*>(culler, 0x18)) {
			trace(Trace::Outcome::NoSystem);
			return;
		}
		Work work;
		work.snapshot = a_snapshot.id;
		work.clearCube = WaterReflectionCubemapFix::SceneChanged();
		Counts().updates.fetch_add(1, std::memory_order_relaxed);
		// The early-out: the map menu is closed and the water is off (flag bit 11) or the interior has no water.
		if (!Global<bool>(508354, 379982)) {
			trace(Trace::Outcome::EffectsOff);
			UpdateExterior(work, a_snapshot);
			Push(std::move(work));
			return;
		}
		auto* ui = RE::UI::GetSingleton();
		auto* strings = RE::InterfaceStrings::GetSingleton();
		auto* tes = RE::TES::GetSingleton();
		const bool map = ui && strings && ui->IsMenuOpen(strings->mapMenu);
		const bool waterOff = (Global<std::uint32_t>(514793, 400942) >> 11) & 1;
		const bool dry = tes && tes->interiorCell && !tes->interiorCell->cellFlags.all(RE::TESObjectCELL::Flag::kHasWater);
		if (!map && (waterOff || dry)) {
			// The engine's resets, the water shapes hidden and the underwater effects off (SE 31412 and 31408, AE 32219 and 32215).
			Global<std::int32_t>(513267, 391008) = 0;
			system->unk010 = 0;
			system->playerUnderwater = false;
			static REL::Relocation<void (*)(RE::TESWaterSystem*)> hideShapes{ REL::RelocationID(31412, 32219) };
			static REL::Relocation<void (*)(RE::TESWaterSystem*)> underwaterOff{ REL::RelocationID(31408, 32215) };
			hideShapes(system);
			underwaterOff(system);
			Counts().early.fetch_add(1, std::memory_order_relaxed);
			trace(Trace::Outcome::WaterOff);
		} else {
			// The game camera's eye and far distance for the water test: the game thread's water update, as the engine runs it,
			// selects the shapes it updates (absolute work, not placed by the eye).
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
			trace(Trace::Outcome::Updated, work.displacement.steps.size());
			DrainFlowRing(work);
		}
		UpdateExterior(work, a_snapshot);
		Push(std::move(work));
	}

	void Render()
	{
		if (!installed)
			return;
		const auto& snapshot = Snapshot::Current();
		if (!snapshot)
			return;
		std::vector<Work> ready;
		{
			std::scoped_lock lock(Pending().mutex);
			auto& items = Pending().items;
			while (!items.empty() && items.front().snapshot <= snapshot->id) {
				ready.push_back(std::move(items.front()));
				items.pop_front();
			}
		}
		// The simulation's state on the render side, and the newest update's mask.
		static Simulation s_simulation;
		static auto& s_mask = *new std::shared_ptr<const Work>;  // never destroyed: the process's end may not free the engine's quad
		const auto stage = [&](const Work& a_work) {
			ImageSpace::StageNativeWater(a_work, s_simulation);
			displacementTarget.store(s_simulation.newest, std::memory_order_release);
		};
		if (ready.empty()) {
			// A repeat draws the mask again, since the post chain cleared it after the last render, and steps that still wait.
			static const Work s_nothing{};
			stage(s_mask && Snapshot::Render().repeat ? *s_mask : s_nothing);
			return;
		}
		Counts().rendered.fetch_add(1, std::memory_order_relaxed);
		// Several updates since the last render point (replaced snapshots): the faces FaceQueue picks, every displacement step and flow
		// copy in order, and the newest update's mask, which holds for its camera only.
		auto merged = std::make_shared<Work>();
		std::size_t mostFaces = 0;
		for (auto& work : ready) {
			if (work.clearCube) {
				merged->clearCube = true;
				Faces().Reset();
			}
			Faces().Add(work.faces);
			mostFaces = std::max(mostFaces, work.faces.size());
			s_simulation.waiting.Append(std::move(work.displacement));
			std::move(work.copies.begin(), work.copies.end(), std::back_inserter(merged->copies));
			merged->mask = std::move(work.mask);
		}
		if (merged->clearCube)
			WaterReflectionCubemapFix::ClearCubemap();
		merged->faces = Faces().Next(mostFaces);
		if (!merged->faces.empty()) {
			const auto result = DCLF::Features::Reflection::ReflectionFaces::DrawRecorded(merged->faces);
			Faces().Settle(merged->faces, result.drawn, result.refused);
			Counts().drawnFaces.fetch_add(std::popcount(result.drawn), std::memory_order_relaxed);
		}
		stage(*merged);
		auto mask = merged->mask ? std::make_shared<Work>() : nullptr;
		if (mask)
			mask->mask = merged->mask;
		if (auto drawn = std::exchange(s_mask, std::move(mask)))
			Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Render, std::move(drawn));
		// The flow copies' sources stay alive until the GPU finished this frame.
		Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Render, std::move(merged));
	}

	std::string TakeStatsLine()
	{
		if (!installed)
			return {};
		auto& c = Counts();
		return fmt::format(
			"[ORG native] water effects: {} water updates on the game thread ({} early-outs), {} faces recorded, {} displacement steps ({} ripples), "
			"{} flow copies, {} underwater masks; {} render points, {} faces drawn",
			c.updates.exchange(0), c.early.exchange(0), c.faces.exchange(0), c.steps.exchange(0), c.ripples.exchange(0), c.copies.exchange(0), c.masks.exchange(0),
			c.rendered.exchange(0),
			c.drawnFaces.exchange(0));
	}
}
