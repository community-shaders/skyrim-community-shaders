// See ParticleLightSprites.h. The component and the lists it publishes are the scene lane's, the blocks the composer lane's.

#include "Features/DrawcallLimitFix/Integrations/LightLimitFix/ParticleLightSprites.h"

#include "Features/DrawcallLimitFix/Features/Effects/EffectConstants.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/LightLimitFix.h"
#include "Features/LightLimitFix/SpriteLights.h"
#include "SceneRenderer/Api/EntryRanges.h"
#include "SceneRenderer/Api/Feature.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/Extensions/ClassifyInputs.h"
#include "SceneRenderer/Extensions/CoordinatorComponents.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Gpu/PlacementRows/BillboardRow.h"
#include "SceneRenderer/Gpu/ScenePublish.h"
#include "SceneRenderer/Observe/ReportSchedule.h"
#include "SceneRenderer/Scene/Model/SceneMirror.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "Simulation/Publication.h"
#include "Snapshot/PresentationClock.h"
#include "Snapshot/Publication.h"
#include "Utils/ColorSpace.h"

#include <ORGModuleServices/Async/PublishedValue.h>
#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <utility>
#include <vector>

namespace DCLF::Integrations::LightLimitFix::ParticleSprites
{
	namespace
	{
		using LLFSprites::Block;
		using LLFSprites::Light;
		using LLFSprites::VertexTint;

		using PropertyFlag = RE::BSShaderProperty::EShaderPropertyFlag;
		constexpr std::uint64_t kSpriteFlags = static_cast<std::uint64_t>(PropertyFlag::kSoftEffect) | static_cast<std::uint64_t>(PropertyFlag::kZBufferTest);
		// Blended, source alpha to one, not alpha tested: the alpha property of the glow sprites.
		constexpr std::uint32_t kSpriteAlphaFlags = 4109;
		constexpr std::uint8_t kTriShapeType = static_cast<std::uint8_t>(RE::BSGeometry::Type::kTriShape);

		const void* BillboardRtti()
		{
			static const REL::Relocation<const RE::NiRTTI*> rtti{ RE::NiBillboardNode::Ni_RTTI };
			return rtti.get();
		}

		const void* EffectRtti()
		{
			static const REL::Relocation<const RE::NiRTTI*> rtti{ RE::BSEffectShaderProperty::Ni_RTTI };
			return rtti.get();
		}

		// ---- The vertex colours, copied with the geometry's record.

		struct TintCopy final : Api::GeometryCopy
		{
			VertexTint tint;
			bool Same(const Api::GeometryCopy& a_other) const override
			{
				const auto* other = Api::CopyAs<TintCopy>(&a_other);
				return other && tint == other->tint;
			}
		};

		/** @brief The capture of every tri-shape: null for all but a possible light with vertex colours. */
		std::shared_ptr<const Api::GeometryCopy> CopyTint(const void* a_geometry)
		{
			const auto& geometry = *static_cast<const RE::BSGeometry*>(a_geometry);  // lifetime-ok: the capture holds the geometry
			const auto& data = geometry.GetGeometryRuntimeData();
			const auto* property = data.shaderProperty.get();
			auto* renderer = data.rendererData;
			if (!property || (static_cast<std::uint64_t>(property->flags.underlying()) & kSpriteFlags) != kSpriteFlags || property->GetRTTI() != EffectRtti())
				return nullptr;
			if (!geometry.parent || geometry.parent->GetRTTI() != BillboardRtti())
				return nullptr;
			using Vertex = RE::BSGraphics::Vertex;
			if (!renderer || !renderer->rawVertexData || !renderer->vertexDesc.HasFlag(Vertex::Flags::VF_COLORS))
				return nullptr;
			const std::uint32_t stride = renderer->vertexDesc.GetSize();
			const std::uint32_t offset = renderer->vertexDesc.GetAttributeOffset(Vertex::Attribute::VA_COLOR);
			const std::uint32_t count = static_cast<const RE::BSTriShape&>(geometry).GetTrishapeRuntimeData().vertexCount;
			if (stride < 4 || offset > stride - 4)
				return nullptr;
			std::array<float, 3> encoded{}, linear{};
			float total = 0.0f;
			std::uint8_t highest = 0;
			const auto* vertices = reinterpret_cast<const std::uint8_t*>(renderer->rawVertexData);
			for (std::uint32_t v = 0; v < count; ++v) {
				const auto* colour = vertices + std::size_t(v) * stride + offset;
				const float weight = colour[3];
				float rgb[3]{ colour[0] / 255.0f, colour[1] / 255.0f, colour[2] / 255.0f };
				for (std::size_t c = 0; c < 3; ++c)
					encoded[c] += rgb[c] * weight;
				Util::ColorSpace::SRGBToLinear(rgb);
				for (std::size_t c = 0; c < 3; ++c)
					linear[c] += rgb[c] * weight;
				total += weight;
				highest = std::max(highest, colour[3]);
			}
			if (!(total > 0.0f))
				return nullptr;
			auto copy = std::make_shared<TintCopy>();
			for (std::size_t c = 0; c < 3; ++c) {
				copy->tint.encoded[c] = encoded[c] / total;
				copy->tint.linear[c] = linear[c] / total;
			}
			copy->tint.alpha = highest / 255.0f;
			copy->tint.tinted = true;
			return copy;
		}

		// ---- The sprites in the scene. Scene lane.

		struct Sprite
		{
			const void* geometry = nullptr;
			const void* property = nullptr;
			VertexTint tint;
			bool operator==(const Sprite&) const = default;
		};

		struct Listed
		{
			Sprite sprite;
			bool cull = false;  // its config hides the sprite itself
			bool held = false;  // it is held out of the drawn set
		};

		struct SpriteState
		{
			ankerl::unordered_dense::map<std::uint32_t, Listed> bySlot;
			std::uint32_t held = 0;
			bool hides = false;  // culled sprites are held out, as of the last pass
			bool dirty = false;  // the list changed since it was last published
		};

		Api::ClassifyInputId hidesInput;  // install
		org::async::PublishedValue<const std::vector<Sprite>> published;
		org::async::PublishedValue<const Block> newest;
		// The report line's: the sprites listed, and those held out of the drawn set.
		std::atomic<std::uint32_t> listedCount{ 0 }, heldCount{ 0 };

		/** @brief Any thread. Whether culled sprites are not drawn. */
		bool HidesSprites()
		{
			const auto& feature = globals::features::lightLimitFix;
			return feature.loaded && feature.settings.EnableParticleLights && feature.settings.EnableParticleLightsCulling;
		}

		std::shared_ptr<void> MakeSpriteState() { return std::make_shared<SpriteState>(); }

		/** @brief Holds a_listed out of the drawn set. An entry that an LOD gate vetoes is the gate's until it lets go (Settle). */
		void Hold(const Api::CoordinatorComponentContext& a_context, SpriteState& a_state, Listed& a_listed)
		{
			if (!a_listed.held) {
				a_listed.held = true;
				++a_state.held;
				a_context.SetCommitLive(true);
			}
			if (a_context.TrackedStateOf(a_listed.sprite.geometry).veto)
				return;
			a_context.SetEntryVeto(a_listed.sprite.geometry, Api::kVetoHold);
			a_context.Requeue(a_listed.sprite.geometry, Api::kRequeueSlots);
		}

		void Release(const Api::CoordinatorComponentContext& a_context, SpriteState& a_state, Listed& a_listed)
		{
			if (!a_listed.held)
				return;
			a_listed.held = false;
			--a_state.held;
			a_context.SetCommitLive(a_state.held != 0);
			if (a_context.TrackedStateOf(a_listed.sprite.geometry).veto != Api::kVetoHold)
				return;
			a_context.SetEntryVeto(a_listed.sprite.geometry, 0);
			a_context.Requeue(a_listed.sprite.geometry, Api::kRequeueSlots);
		}

		void PublishSprites(SpriteState& a_state)
		{
			if (!std::exchange(a_state.dirty, false))
				return;
			auto sprites = std::make_shared<std::vector<Sprite>>();
			sprites->reserve(a_state.bySlot.size());
			for (const auto& [slot, listed] : a_state.bySlot)
				sprites->push_back(listed.sprite);
			if (listedCount.exchange(static_cast<std::uint32_t>(sprites->size()), std::memory_order_relaxed) == 0 && !sprites->empty())
				logger::info("[DCLF] particle lights: {} sprites give a light, {} of them not drawn", sprites->size(), a_state.held);
			heldCount.store(a_state.held, std::memory_order_relaxed);
			published.Publish(std::move(sprites));
		}

		void SpriteLeft(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot)
		{
			auto& state = a_context.State<SpriteState>();
			const auto it = state.bySlot.find(a_slot);
			if (it == state.bySlot.end())
				return;
			Release(a_context, state, it->second);
			state.bySlot.erase(it);
			state.dirty = true;
		}

		/** @brief The light a leaf gives by its records, or none (a null geometry). */
		Listed SpriteOf(const RE::BSGeometry* a_geometry, const SceneCapture::LeafView& a_leaf)
		{
			const auto* property = SceneCapture::LeafView::Port(a_leaf.property);
			if (!property || property->port != Features::Effects::kMaterialKindEffect || !(property->feature & Features::Effects::kEffectParticleLight) ||
				(property->flags & kSpriteFlags) != kSpriteFlags)
				return {};
			if (!a_leaf.alpha || a_leaf.alpha->flags != kSpriteAlphaFlags || !a_leaf.parent || a_leaf.parent->rtti != BillboardRtti())
				return {};
			Listed listed;
			listed.sprite.geometry = a_geometry;
			listed.sprite.property = property->key;
			if (const auto* copy = a_leaf.geometry ? Api::CopyAs<TintCopy>(a_leaf.geometry->copy.get()) : nullptr)
				listed.sprite.tint = copy->tint;
			if (!(property->flags & static_cast<std::uint64_t>(PropertyFlag::kVertexAlpha)))
				listed.sprite.tint.alpha = 1.0f;
			listed.cull = (property->feature & Features::Effects::kEffectParticleLightCull) != 0;
			return listed;
		}

		void SpriteResident(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot)
		{
			auto& state = a_context.State<SpriteState>();
			const auto* geometry = a_context.LayerSlot(a_slot) ? nullptr : a_context.ObjectGeometry(a_slot);
			auto now = geometry ? SpriteOf(geometry, a_context.Mirror().Leaf(geometry)) : Listed{};
			if (!now.sprite.geometry) {
				SpriteLeft(a_context, a_slot);
				return;
			}
			if (const auto it = state.bySlot.find(a_slot); it != state.bySlot.end() && it->second.sprite.geometry != now.sprite.geometry)
				SpriteLeft(a_context, a_slot);
			auto& listed = state.bySlot[a_slot];
			if (!(listed.sprite == now.sprite)) {
				listed.sprite = now.sprite;
				state.dirty = true;
			}
			listed.cull = now.cull;
			if (listed.cull && state.hides)
				Hold(a_context, state, listed);
			else
				Release(a_context, state, listed);
		}

		void SpriteJoinsDone(const Api::CoordinatorComponentContext& a_context)
		{
			auto& state = a_context.State<SpriteState>();
			if (const bool hides = Extensions::ClassifyInputOn(hidesInput); hides != state.hides) {
				state.hides = hides;
				for (auto& [slot, listed] : state.bySlot) {
					if (listed.cull && hides)
						Hold(a_context, state, listed);
					else
						Release(a_context, state, listed);
				}
				heldCount.store(state.held, std::memory_order_relaxed);
			}
			PublishSprites(state);
		}

		/** @brief An LOD gate that flipped or closed dropped its veto of a sprite under it: the hold goes back. */
		void SpriteSettle(const Api::CoordinatorComponentContext& a_context, bool)
		{
			auto& state = a_context.State<SpriteState>();
			if (!state.held)
				return;
			for (const auto& [slot, listed] : state.bySlot)
				if (listed.held && !a_context.TrackedStateOf(listed.sprite.geometry).veto)
					a_context.SetEntryVeto(listed.sprite.geometry, Api::kVetoHold);
		}

		// Residents can leave in a pass with no joins.
		void SpritesPublished(const Api::CoordinatorComponentContext& a_context) { PublishSprites(a_context.State<SpriteState>()); }

		void SpritesReset(const Api::CoordinatorComponentContext& a_context)
		{
			auto& state = a_context.State<SpriteState>();
			for (auto& [slot, listed] : state.bySlot)
				Release(a_context, state, listed);
			state.bySlot.clear();
			state.dirty = true;
		}

		// ---- The blocks.

		/** @brief a_sprite's values in a_table. False when it has none there: it left the world, or came after the cut. */
		bool ReadSprite(const ScenePublish::SceneTable& a_table, const Sprite& a_sprite, Light& a_out)
		{
			const ScenePublish::Placement* placement = nullptr;
			LightingShadingInputs shading;
			if (a_table.PlacementOf(a_sprite.geometry, placement) != ScenePublish::ChainState::Known || !placement ||
				a_table.ShadingOf(a_sprite.property, a_sprite.geometry, shading) != ScenePublish::ChainState::Known)
				return false;
			ScenePublish::ChainFacts facts;
			(void)ScenePublish::ChainFactsOf(a_sprite.geometry, facts);
			using Clock = Simulation::Publication::Clock;
			a_out.geometry = a_sprite.geometry;
			a_out.clock = static_cast<std::uint8_t>(facts.owner && ScenePublish::MainOwner(facts.owner, facts.ownerType) ? Clock::Main : Clock::Lane);
			a_out.turn = placement->turn;
			if (a_out.turn)
				a_out.position = { (*a_out.turn)[0][3], (*a_out.turn)[1][3], (*a_out.turn)[2][3] };
			else
				a_out.position = { placement->transform[3], placement->transform[7], placement->transform[11] };
			a_out.radius = placement->transform[27];
			a_out.baseColour = { shading.portColour[0], shading.portColour[1], shading.portColour[2] };
			a_out.baseScale = shading.portColour[3];
			if (shading.hasEmissive)
				a_out.emittance = { shading.emissive[0], shading.emissive[1], shading.emissive[2] };
			a_out.tint = a_sprite.tint;
			return true;
		}

		/** @brief The main thread, at each sampling job's cut. The block is made where the job's table is. */
		void FollowCut(const ScenePublish::Promised<ScenePublish::SceneTable>& a_table)
		{
			const auto& building = ::Snapshot::Building();
			if (!building)
				return;
			using Clock = Simulation::Publication::Clock;
			std::array<double, 2> times{};
			times[static_cast<std::size_t>(Clock::Main)] = ::Snapshot::PresentationClock::MainTime(*building);
			if (building->sim)
				times[static_cast<std::size_t>(Clock::Lane)] = ::Snapshot::PresentationClock::LaneTime(*building->sim);
			a_table.WhenMade([id = building->id, times](const std::shared_ptr<const ScenePublish::SceneTable>& a_made) {
				const auto sprites = published.Load();
				const bool any = a_made && sprites && !sprites->empty();
				if (!any)
					if (const auto last = newest.Read(); !last || last->lights.empty())
						return;
				auto block = std::make_shared<Block>();
				block->id = id;
				block->times = times;
				if (any) {
					block->lights.reserve(sprites->size());
					for (const auto& sprite : *sprites)
						if (Light light; ReadSprite(*a_made, sprite, light))
							block->lights.push_back(std::move(light));
				}
				newest.Publish(std::move(block));
			});
		}

		std::shared_ptr<const Block> Newest() { return newest.Load(); }

		/** @brief The place and radius a_turn gives a sprite for a camera, its outermost billboard at a_place. Render thread. */
		std::array<float, 4> Turned(const LLFSprites::Turn& a_turn, const std::array<float, 3>& a_place, const RE::NiMatrix3& a_rotation, const RE::NiPoint3& a_eye)
		{
			namespace Rows = SceneRenderer::PlacementRows;
			static std::vector<std::array<float, 4>> turnRows;
			static std::vector<float> palette;
			turnRows.assign(a_turn->begin(), a_turn->begin() + Rows::TurnBlendedRows(*a_turn));
			for (std::size_t c = 0; c < 3; ++c)
				turnRows[c][3] = a_place[c];
			palette.resize(std::size_t(Rows::TurnPaletteRows(*a_turn)) * 4);
			float world[12], bound[4];
			Rows::TurnTo(*a_turn, turnRows.front().data(), Rows::Viewer::Of(a_rotation, a_eye), world, bound, palette.data());
			return { world[3], world[7], world[11], bound[3] };
		}

		void Lines(std::uint32_t a_frame)
		{
			const auto listed = listedCount.load(std::memory_order_relaxed);
			if (!listed || !Reports::Due(a_frame))
				return;
			const auto block = newest.Load();
			logger::info("[DCLF] particle lights: {} sprites listed, {} not drawn, {} lights in the newest block", listed, heldCount.load(std::memory_order_relaxed),
				block ? block->lights.size() : 0u);
		}
	}

	void Install(Api::InstallContext& a_context)
	{
		// A change drops the classification caches, so a pass runs and SpriteJoinsDone sees it.
		hidesInput = a_context.RegisterClassifyInput({ .name = "particle light sprites hidden", .sample = &HidesSprites });
		a_context.RegisterGeometryType({ .geometryType = kTriShapeType, .ported = true, .copy = &CopyTint });
		a_context.RegisterCoordinatorComponent({ .name = "particle light sprites",
			.make = &MakeSpriteState,
			.residency = { .resident = &SpriteResident, .left = &SpriteLeft },
			.accumulate = { .joinsDone = &SpriteJoinsDone },
			.retirement = { .reset = &SpritesReset },
			.commit = { .settle = &SpriteSettle, .published = &SpritesPublished } });
		a_context.RegisterReportLines({ .name = "particle lights", .point = Api::ReportPoint::RenderThread, .lines = &Lines });
		ScenePublish::FollowCuts(&FollowCut);
		LLFSprites::SetSource({ .newest = &Newest, .turned = &Turned });
	}
}
