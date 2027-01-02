// Grass's GPU tables and programs, and the depth commit that uploads the mirror's changes and the frame's draw row into them.

#include "Features/DrawcallLimitFix/Features/Grass/GrassTables.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "EnginePorts/Textures/TextureFeedback.h"
#include "Features/DrawcallLimitFix/Features/Grass/GrassMirror.h"
#include "Features/GrassCollision.h"
#include "Features/GrassOptimizations.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Extensions/SceneResources.h"
#include "SceneRenderer/Gpu/NamedRefs.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesRhi.h"
#include "SceneRenderer/Gpu/PooledBackings.h"
#include "SceneRenderer/Observe/LeaseEvents.h"
#include "SceneRenderer/Render/Dropped.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Render/LoadHold.h"
#include "SceneRenderer/Render/Payload/Uploads.h"
#include "SceneRenderer/Render/Payload/Versioned.h"
#include "SceneRenderer/Render/Resources/Helpers.h"
#include "SceneRenderer/Render/Resources/SceneBufferSet.h"
#include "SceneRenderer/Render/Resources/SceneBuffers.h"
#include "SceneRenderer/Render/Resources/TableSizes.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/PresentationClock.h"
#include "TextureStreaming/Streamer.h"
#include "Utils/Zones.h"

#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/ShaderBindings.h"
#include <Resources/Buffers/Buffer.h>
#include <rhi.h>

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Gpu/SetupPrograms.h"
#include <algorithm>
#include <cmath>
#include <cstdint>

#include <cstring>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace DCLF::Features::Grass
{
	namespace
	{
		using namespace GrassInstances;

		Api::SceneResourcesId tablesId;

		static_assert(TextureFeedback::kGrassSlots == kMaxDrawSlots);

		constexpr std::uint64_t kInstanceSlotBytes = sizeof(Instance) + sizeof(std::uint32_t) + sizeof(InstanceFrame) + kVisibleUnitBytes;
		constexpr std::uint32_t kInitialInstances = 256 * 1024, kInitialShapes = 4096, kInitialMeshes = 256;

		// Taken at DCLF's frame start on the game side. From BSGrassShader::SetupGeometry and SetupTechnique.
		enum GameValue : std::uint32_t
		{
			kWindTimer,     // the timer at AE 390957
			kWindStrength,  // the grass wind clamped to 60, times fWindGrassMultiplier:Display
			kShadowClamp,   // the sun's direction .w
			kFogNearW,      // the sun's colour .w
			kSun,           // 1 with ShadowSceneNode 0's sun light, then its direction (negated), diffuse and ambient
			kSunDirection,
			kSunDiffuse = kSunDirection + 3,
			kSunAmbient = kSunDiffuse + 3,
			kCamera = kSunAmbient + 3,  // 1 with the world camera, then its frustum's top
			kCameraTop,
			kAlphaParams,                   // two floats
			kFadeClock = kAlphaParams + 2,  // the engine's frame times (BSShaderManager::State timerValues[1]) summed over the captures
			kShadowsOnGrass,                // the INI settings: bShadowsOnGrass:Display, then three of the section Grass
			kFadeStart,
			kFadeRange,
			kFadeInTime,
			kGameValues,
		};
		Api::FrameGlobalsSlot gameSlot;  // install

		float IniFloat(const char* a_name, float a_fallback)
		{
			auto* setting = CS_ENGINE_READ(Ini, RE::GetINISetting(a_name));
			return setting ? setting->GetFloat() : a_fallback;
		}

		void CaptureGameValues(float* a_out)
		{
			a_out[kWindTimer] = Engine::Global<float>(Address::kWindTimer);
			a_out[kWindStrength] = std::min(Engine::Global<float>(Address::kWindSpeed), 60.0f) * Engine::Global<float>(Address::kWindGrassMultiplier);
			a_out[kShadowClamp] = Engine::Global<float>(Address::kShadowClampValue);
			a_out[kFogNearW] = Engine::Global<float>(Address::kFogNearColorW);
			auto* state = CS_ENGINE_READ(ShaderManagerState, globals::game::smState);
			auto* scene = state ? state->shadowSceneNode[0] : nullptr;
			auto* sun = scene ? scene->GetRuntimeData().sunLight : nullptr;
			if (auto* light = sun ? static_cast<RE::NiDirectionalLight*>(sun->light.get()) : nullptr) {
				const auto& direction = light->GetWorldDirection();
				const auto& data = light->GetLightRuntimeData();
				a_out[kSun] = 1.0f;
				const float values[9]{ -direction.x, -direction.y, -direction.z, data.diffuse.red, data.diffuse.green, data.diffuse.blue, data.ambient.red,
					data.ambient.green, data.ambient.blue };
				std::memcpy(a_out + kSunDirection, values, sizeof(values));
			}
			if (auto* camera = CS_ENGINE_READ(Camera, RE::Main::WorldRootCamera())) {
				a_out[kCamera] = 1.0f;
				a_out[kCameraTop] = std::abs(camera->GetRuntimeData2().viewFrustum.fTop);
			}
			a_out[kAlphaParams] = Engine::Global<float>(Address::kAlphaParams);
			a_out[kAlphaParams + 1] = Engine::Global<float>(Address::kAlphaParams + 4);
			// Once per capture, so a repeated or a dropped render changes nothing. A double, since after a day and a half a frame's time is below a
			// float's step.
			static double fadeClock = 0.0;
			if (state)
				fadeClock += state->timerValues[1];
			a_out[kFadeClock] = static_cast<float>(fadeClock);
			// Finding a setting by name scans every INI setting, and they live as long as the game.
			static const RE::Setting* shadowsOnGrass = RE::GetINISetting("bShadowsOnGrass:Display");
			const auto* shadows = CS_ENGINE_READ(Ini, shadowsOnGrass);
			a_out[kShadowsOnGrass] = !shadows || shadows->GetBool() ? 1.0f : 0.0f;
			static const float fadeStart = IniFloat("fGrassStartFadeDistance:Grass", 6000.0f);
			static const float fadeRange = IniFloat("fGrassFadeRange:Grass", 2000.0f);
			static const float fadeInTime = IniFloat("fGrassFadeInTime:Grass", 0.0f);
			a_out[kFadeStart] = fadeStart;
			a_out[kFadeRange] = fadeRange;
			a_out[kFadeInTime] = fadeInTime;
		}

		float Taken(std::uint32_t a_value)
		{
			return gameSlot ? FrameGlobals::Current().features[gameSlot.first + a_value] : 0.0f;
		}

		// The engine's timer, 1/600 of a turn a unit, at the render's own game time, so it moves on every render. The shader multiplies it by the
		// shape's wave period. Render owner.
		float WindTimeBase()
		{
			static Snapshot::Presented<double, Snapshot::ClockTraits> timer;
			const double ticket = Taken(kWindTimer);
			const double presented = Snapshot::PresentationClock::AtGameTime(timer, FrameGlobals::Current().gameTime, ticket);
			return static_cast<float>(presented) * (1.0f / 600.0f) * 6.28318f;
		}

		void WriteWind(const GrassTables& a_tables, DrawRow& a_row)
		{
			a_row.wind.engineStrength = a_row.windVector[2];
			if (!a_tables.windy)
				return;
			const auto& wind = a_tables.wind;
			a_row.wind.constants = wind.constants;
			std::copy_n(wind.stormTime, 2, a_row.wind.stormTime);
			a_row.wind.enabled = 1;
			a_row.windVector[2] *= wind.swayScale;
			if (wind.followShared) {
				std::copy_n(wind.direction, 2, a_row.windVector);
				a_row.windVector[3] = 1.0f;
			}
		}

		// From ShadowSceneNode 0's sun light, as SetupGeometry reads it.
		void SampleLight(DrawRow& a_row)
		{
			a_row.dirLightDirection[3] = Taken(kShadowClamp);
			a_row.dirLightColor[3] = Taken(kFogNearW);
			if (Taken(kSun) == 0.0f)
				return;
			for (std::uint32_t c = 0; c < 3; ++c) {
				a_row.dirLightDirection[c] = Taken(kSunDirection + c);
				a_row.dirLightColor[c] = Taken(kSunDiffuse + c);
				a_row.ambientColor[c] = Taken(kSunAmbient + c);
			}
		}

		// Follows Grass Optimizations' CullParams. False without a camera.
		bool SampleCull(DrawRow& a_row)
		{
			auto* renderer = CS_ENGINE_READ(Renderer, globals::game::renderer);
			if (Taken(kCamera) == 0.0f || !renderer)
				return false;
			const auto published = globals::features::grassOptimizations.published.Read();
			const auto settings = published ? *published : GrassOptimizations::VanillaSettings();
			const float vanillaMax = Taken(kFadeStart) + Taken(kFadeRange);
			const float maxDistance = settings.RenderDistanceOverride > 0.0f ? settings.RenderDistanceOverride : vanillaMax;
			auto& cull = a_row.cull;
			cull.edgeFadeFraction = settings.EnableEdgeFade ? std::clamp(settings.EdgeFadeFraction, 0.0f, 1.0f) : 0.0f;
			cull.fullDetailPx = settings.FullDetailPixelSize;
			cull.minKeep = std::clamp(settings.MinDensity, 0.0f, 1.0f);
			cull.fadeBand = 0.15f;
			cull.costBias = settings.MeshCostBias;
			cull.costBiasStart = std::max(0.0f, settings.CostBiasStartDistance);
			const auto [screenWidth, screenHeight] = renderer->GetScreenSize();
			const float top = Taken(kCameraTop);
			cull.projScale = top > 0.0f ? static_cast<float>(screenHeight) / (2.0f * top) : 0.0f;
			cull.maxDistSq = maxDistance * maxDistance;
			cull.alphaParam1 = Taken(kAlphaParams);
			// Grass Optimizations ends the engine's fade at its own render distance.
			cull.alphaParam2 = published ? maxDistance : Taken(kAlphaParams + 1);
			cull.invisibleFadeCull = settings.InvisibleFadeCull;
			cull.simpleShadingPx = std::max(0.0f, settings.SimpleShadingPixelSize);
			const float collision = std::max(0.0f, settings.CollisionDistance);
			cull.collisionDistSq = collision * collision;
			cull.midLodPx = settings.MidLODPixelSize;
			cull.farLodPx = settings.EnableMidLOD ? std::min(settings.FarLODPixelSize, settings.MidLODPixelSize) : settings.FarLODPixelSize;
			cull.lodBandPx = std::max(0.0f, settings.MeshLODBandPixels);
			cull.occlusionDepthBias = std::max(0.0f, settings.OcclusionDepthBias);
			cull.occlusionTightness = std::clamp(settings.OcclusionTightness, 0.0f, 1.0f);
			cull.flags = (settings.EnableMeshLOD && settings.EnableMidLOD ? kCullMidLod : 0u) | (settings.EnableMeshLOD && settings.EnableFarLOD ? kCullFarLod : 0u) |
			             (settings.EnableOcclusionCulling ? kCullOcclusion : 0u);
			return true;
		}

		ID3D11ShaderResourceView* ViewOf(const RE::NiSourceTexture* a_texture)
		{
			return a_texture && a_texture->rendererTexture ? reinterpret_cast<ID3D11ShaderResourceView*>(a_texture->rendererTexture->resourceView) : nullptr;
		}

		enum class Placeholder
		{
			White,
			Black,
			FlatNormal
		};

		// Stands in for a PBR tier's missing maps, and for the shadow mask without bShadowsOnGrass.
		ID3D11ShaderResourceView* DefaultView(Placeholder a_kind)
		{
			auto* state = CS_ENGINE_READ(GraphicsState, globals::game::graphicsState);
			if (!state)
				return nullptr;
			auto& data = state->GetRuntimeData();
			switch (a_kind) {
			case Placeholder::Black:
				return ViewOf(data.defaultTextureBlack.get());
			case Placeholder::FlatNormal:
				return ViewOf(data.defaultTextureNormalMap.get());
			default:
				return ViewOf(data.defaultTextureWhite.get());
			}
		}

		template <class Row>
		bool Bind(OwnedRow<Row>& a_row, DescriptorIndex Row::* a_field, ID3D11ShaderResourceView* a_view)
		{
			auto& textures = GpuTextures::Get();
			GpuTextures::Binding binding;
			return textures.ResolveBinding(a_view, 0).Take(binding).Ready() && a_row.Bind(a_field, textures.OfKind(std::move(binding), GpuTextures::ViewKind::Texture2D));
		}

		constexpr Util::Outcome kBound{ .answer = Util::Answer::Ready };

		// Follows a streamed texture's window, and waits for the first one to be loaded in the background.
		Util::Outcome BindFollowing(OwnedRow<TextureRow>& a_row, DescriptorIndex TextureRow::* a_field, ID3D11ShaderResourceView* a_view)
		{
			if (!a_view)
				return { .why = "one of its textures was not loaded" };
			auto& textures = GpuTextures::Get();
			GpuTextures::Binding binding;
			const Util::Outcome outcome = textures.ResolveFollowingWindow(a_view, 0).Take(binding);
			if (outcome.Ready() && !a_row.Bind(a_field, textures.OfKind(std::move(binding), GpuTextures::ViewKind::Texture2D)))
				return { .why = "one of its textures has no descriptor" };
			return outcome;
		}

		template <class Row>
		bool BindSampler(OwnedRow<Row>& a_row, DescriptorIndex Row::* a_field, std::uint32_t a_address, std::uint32_t a_filter)
		{
			return a_row.Bind(a_field, GpuTextures::Get().SamplerBinding(a_address, a_filter));
		}

		constexpr std::size_t kTierTextures = 7;
		constexpr std::array<DescriptorIndex TextureRow::*, kTierTextures> kTextureFields{ &TextureRow::diffuseIndex, &TextureRow::normalIndex, &TextureRow::rmaosIndex,
			&TextureRow::featuresIndex, &TextureRow::fuzzIndex, &TextureRow::emissiveIndex, &TextureRow::displacementIndex };

		using TierViews = std::array<ID3D11ShaderResourceView*, kTierTextures>;

		// In kTextureFields' order, null for a missing one.
		TierViews OwnViews(const TierTextures& a_textures)
		{
			return { ViewOf(a_textures.diffuse), ViewOf(a_textures.normal), ViewOf(a_textures.rmaos), ViewOf(a_textures.features0), ViewOf(a_textures.features1),
				ViewOf(a_textures.emissive), ViewOf(a_textures.displacement) };
		}

		// Without True PBR a tier's row names the diffuse only.
		TierViews BoundViews(const TierTextures& a_textures, bool a_pbr)
		{
			if (!a_pbr)
				return { ViewOf(a_textures.diffuse) };
			// Emissive is read whenever the full mesh has it, also in a tier without maps.
			constexpr std::array<Placeholder, kTierTextures> kPlaceholders{ Placeholder::White, Placeholder::FlatNormal, Placeholder::White, Placeholder::White, Placeholder::White,
				Placeholder::Black, Placeholder::White };
			TierViews views = OwnViews(a_textures);
			for (std::size_t i = 1; i < views.size(); ++i)
				if (!views[i])
					views[i] = DefaultView(kPlaceholders[i]);
			return views;
		}

		// Rebinds when a texture's window changed. Until every texture is there, the row keeps its last bindings, which own their windows.
		Util::Outcome BindTier(Bucket::Tier& a_tier, bool a_pbr)
		{
			if (a_tier.bound)
				return kBound;
			DCLF_ZONE("CS.DCLF.Grass.BindTier");
			OwnedRow<TextureRow> row;
			const auto views = BoundViews(a_tier.textures, a_pbr);
			if (a_pbr) {
				row.Plain().layoutTexel = kPlainLayoutTexel;
			} else if (views[0]) {
				std::array<float, 4> texel{};
				const auto state = TextureStreaming::FileTexel(views[0], texel);
				if (state == TextureStreaming::TexelState::Pending)
					return { Util::Answer::Pending, Util::Wake::WindowInstalled, "its diffuse texture's file is being read" };
				row.Plain().layoutTexel = state == TextureStreaming::TexelState::Ready ? PackLayoutTexel(texel) : 0u;
			}
			for (std::size_t i = 0; i < (a_pbr ? kTierTextures : 1); ++i)
				if (const Util::Outcome bound = BindFollowing(row, kTextureFields[i], views[i]); !bound.Ready())
					return bound;
			a_tier.row = std::move(row);
			a_tier.drawable = true;
			a_tier.bound = true;
			return kBound;
		}

		// Clamped as BSGrassShader::SetupTechnique does. With wrap, the opposite edge's stems bleed into the card's corners.
		bool BindSamplers(OwnedRow<BucketRow>& a_row, const BucketKey& a_key)
		{
			constexpr std::uint32_t kDiffuseAddress = 0;
			return BindSampler(a_row, &BucketRow::depthSampler, kDiffuseAddress, 2) && BindSampler(a_row, &BucketRow::colourSampler, kDiffuseAddress, 3) &&
			       (!a_key.pbr || BindSampler(a_row, &BucketRow::pbrSampler, std::min(a_key.clampMode, 3u), 3));
		}

		// False when a tier has to be tried again.
		bool BindBucket(Bucket& a_bucket)
		{
			a_bucket.row.pbrParams1[3] = ViewOf(a_bucket.tiers[0].textures.displacement) ? a_bucket.source.pbr.params5[1] : 0.0f;
			bool bound = true;
			for (std::uint32_t t = 0; t < kTiers; ++t) {
				auto& tier = a_bucket.tiers[t];
				if (!a_bucket.meshes[t])
					continue;
				const Util::Outcome outcome = BindTier(tier, a_bucket.key.pbr);
				if (outcome.Ready())
					continue;
				bound = false;
				if (!outcome.Waits() && !tier.drawable && !std::exchange(tier.reported, true)) {
					const auto* diffuse = tier.textures.diffuse;
					NoteDropped("grass", outcome.why, diffuse && diffuse->name.c_str() ? diffuse->name.c_str() : "a texture without a name");
				}
			}
			return bound;
		}

		// Until a LOD tier has all its textures, a more detailed one stands in for it. Without the full mesh's, or without the samplers, the bucket draws
		// nothing. False without the samplers, which can be there at a later commit.
		bool SendBucket(const Bucket& a_bucket, const GrassTables& a_tables, Draws::LatchedUploads& a_uploads, std::uint64_t a_offset)
		{
			OwnedRow<BucketRow> row(a_bucket.row);
			const bool samplers = BindSamplers(row, a_bucket.key);
			auto& plain = row.Plain();
			constexpr std::array<std::uint32_t, kTiers> kTierFlags{ 0u, kBucketTierOne, kBucketTierTwo };
			for (std::uint32_t t = 0; t < kTiers; ++t) {
				const auto& tier = a_bucket.tiers[t];
				const std::uint64_t offset = a_offset + offsetof(BucketEntry, textures) + t * sizeof(TextureRow);
				if (tier.drawable && samplers) {
					a_uploads(a_tables.buckets, tier.row, offset);
					continue;
				}
				const TextureRow none{};
				a_uploads(a_tables.buckets, &none, sizeof(none), offset);
				plain.flags &= ~kTierFlags[t];
				if (t == 0)
					plain.instanceCount = 0;
				else
					plain.mesh[t] = kNoMesh;
			}
			a_uploads(a_tables.buckets, row, a_offset);
			return samplers;
		}

		// A superseded import still holds its old storage until its tier is bound again.
		void FollowRelocatedTextures(GrassTables& a_tables, Mirror& a_mirror)
		{
			DCLF_ZONE("CS.DCLF.Grass.FollowRelocatedTextures");
			std::vector<ID3D11ShaderResourceView*> moved;
			const bool complete = GpuTextures::Get().RelocatedViews(a_tables.relocationCursor, moved);
			if (complete && moved.empty())
				return;
			const ankerl::unordered_dense::set<ID3D11ShaderResourceView*> views(moved.begin(), moved.end());
			for (std::uint32_t slot = 0; slot < a_mirror.BucketSlots(); ++slot) {
				auto* bucket = a_mirror.SlotBucket(slot);
				if (!bucket)
					continue;
				bool moves = false;
				for (auto& tier : bucket->tiers) {
					if (!tier.bound)
						continue;
					const auto bound = BoundViews(tier.textures, bucket->key.pbr);
					if (complete && std::ranges::none_of(bound, [&](auto* a_view) { return a_view && views.contains(a_view); }))
						continue;
					tier.bound = false;
					moves = true;
				}
				if (moves)
					a_mirror.MarkBucket(slot);
			}
		}

		const SetupPrograms::Compute kCullProgram{ "DCLF grass cull", [] {
													  ComputeProgram::Desc desc{ .source = kGrassCullShader, .constantWords = kGrassCullConstantWords };
													  if (globals::features::grassCollision.loaded)
														  desc.defines.emplace_back(L"GRASS_WIND", L"");
													  return desc;
												  } };
		const SetupPrograms::Compute kArgsProgram{ "DCLF grass arguments", [] { return ComputeProgram::Desc{ .source = kGrassArgsShader, .constantWords = kGrassArgsConstantWords }; } };
		const SetupPrograms::Compute kIndicesProgram{ "DCLF grass indices", [] { return ComputeProgram::Desc{ .source = kGrassIndicesShader, .constantWords = kGrassIndicesConstantWords }; } };

		const SetupPrograms::Compute kLightingProgram{ "DCLF grass lighting", [] {
														  ComputeProgram::Desc desc{ .source = kGrassLightingShader, .constantWords = kGrassLightingConstantWords };
														  for (auto* feature : Feature::GetFeatureList()) {
															  if (!feature->loaded || !feature->HasShaderDefine(RE::BSShader::Type::Grass))
																  continue;
															  const auto name = feature->GetShaderDefineName();
															  for (const std::string_view used : { "GRASS_LIGHTING", "SKYLIGHTING", "EXP_HEIGHT_FOG", "PHYSICAL_SKY", "TERRAIN_SHADOWS", "CLOUD_SHADOWS" })
																  if (name == used)
																	  desc.defines.emplace_back(std::wstring(name.begin(), name.end()), L"");
														  }
														  return desc;
													  } };

		std::shared_ptr<void> Setup(Api::SceneResourcesSetup& a_setup)
		{
			auto tables = std::make_shared<GrassTables>();
			tables->cull = kCullProgram.Get();
			tables->args = kArgsProgram.Get();
			tables->copyIndices = kIndicesProgram.Get();
			tables->lighting = kLightingProgram.Get();
			const std::uint32_t instances = kInitialInstances;
			// By a quarter, not to a power of two: large lists reach millions of instances at 72 bytes each.
			auto make = [](std::uint32_t a_units, std::uint32_t a_unitBytes, bool a_uav, const char* a_name, org::services::GrowthPolicy a_policy = {},
							std::optional<org::services::ShrinkPolicy> a_shrink = std::nullopt) {
				return Draws::MakeVersioned(Draws::CreateWords(std::uint64_t(a_units) * a_unitBytes / 4, a_uav, a_name), { .extent = { 0, a_unitBytes, 4 }, .policy = a_policy, .shrink = a_shrink });
			};
			constexpr auto instanceGrowth = Draws::TableSizes::kGrassInstances.Growth();
			constexpr auto instanceShrink = Draws::TableSizes::kGrassInstances.Shrink();
			tables->instances = make(instances, sizeof(Instance), false, "cs.dclf.grass-instances", instanceGrowth, instanceShrink);
			tables->owners = make(instances, 4, false, "cs.dclf.grass-owners", instanceGrowth, instanceShrink);
			tables->frame = make(instances, sizeof(InstanceFrame), true, "cs.dclf.grass-frame", instanceGrowth, instanceShrink);
			tables->visible = make(instances, kVisibleUnitBytes, true, "cs.dclf.grass-visible", instanceGrowth, instanceShrink);
			tables->shapes = make(kInitialShapes, sizeof(ShapeRow), false, "cs.dclf.grass-shapes");
			tables->buckets = Draws::CreateWords(kMaxBuckets * sizeof(BucketEntry) / 4, false, "cs.dclf.grass-buckets");
			tables->meshes = make(kInitialMeshes, sizeof(MeshRow), false, "cs.dclf.grass-meshes");
			tables->draw = Draws::CreateWords(sizeof(DrawRow) / 4, false, "cs.dclf.grass-draw");
			tables->draws = Draws::CreateWords(kDrawsBytes / 4, true, "cs.dclf.grass-draws");
			tables->light = Draws::CreateWords(kLightTableBytes / 4, true, "cs.dclf.grass-light");
			tables->indexArena = make(kInitialArenaIndices / kArenaUnitIndices, 4, true, "cs.dclf.grass-indices");
			auto device = a_setup.device;
			// Only checks that refs can be made. Each frame's draw row carries the real ones.
			auto refOf = [&](org::Buffer& a_buffer) { return RenderGraph::DeclaredRefOf(device, a_buffer); };
			tables->drawRef = refOf(*tables->draw);
			tables->bucketsRef = refOf(*tables->buckets);
			tables->lightRef = refOf(*tables->light);
			bool addressed = tables->drawRef && tables->bucketsRef && tables->lightRef;
			for (const auto* table : { &tables->instances, &tables->owners, &tables->frame, &tables->visible, &tables->shapes, &tables->meshes, &tables->indexArena })
				addressed = addressed && static_cast<bool>(refOf(*(*table)->Get()));
			if (!addressed)
				::RenderGraph::Fatal("Drawcall Limit Fix", "grass's tables have no buffer view ref");
			a_setup.Plain(tables->draw);
			a_setup.Plain(tables->draws);
			a_setup.Plain(tables->buckets);
			a_setup.Plain(tables->light);
			a_setup.Latched(tables->draw, sizeof(DrawRow));
			a_setup.Latched(tables->draws, sizeof(DrawsHeader));
			return tables;
		}

		/**
		 * @brief The tables with a row per instance slot. New ones need a long upload of every instance, so they shrink during a load, whose menu
		 * hides it, and in play only when at most a quarter is used.
		 */
		void RequireInstances(Draws::GrowthBuild& a_build, const GrassTables& a_tables, std::uint64_t a_need)
		{
			constexpr auto& rule = Draws::TableSizes::kGrassInstances;
			auto& set = Draws::SceneBufferSet::Get();
			const bool held = Scene::FrameView::LoadingMenuOpen() && LoadHold::MenuHeld();
			const auto units = set.Units(a_build, a_tables.instances);
			const bool shrink = (held || a_need <= units / 4) && rule.Low(units, a_need) && SceneRenderer::PooledBackings::RoomFor(rule.Fresh(a_need) * kInstanceSlotBytes);
			for (const auto* table : { &a_tables.instances, &a_tables.owners, &a_tables.frame, &a_tables.visible })
				set.Require(a_build, *table, Draws::TableSizes::Ask(set.Units(a_build, *table), a_need, shrink));
		}

		// Never below the first capacity (about 17 MB), or the first exterior commits after an interior cannot fit any grass.
		void Require(const Api::SceneResourcesRequirements& a_requirements)
		{
			const auto& tables = a_requirements.State<GrassTables>();
			const auto& inputs = a_requirements.inputs;
			auto& set = Draws::SceneBufferSet::Get();
			const auto floor = [&](std::uint32_t a_input, std::uint32_t a_initial) { return std::max<std::uint64_t>(inputs[a_input], a_initial); };
			RequireInstances(a_requirements.build, tables, floor(kInstanceSlotsInput, kInitialInstances));
			set.Require(a_requirements.build, tables.shapes, floor(kShapeSlotsInput, kInitialShapes));
			set.Require(a_requirements.build, tables.meshes, floor(kMeshSlotsInput, kInitialMeshes));
			set.Require(a_requirements.build, tables.indexArena, (floor(kArenaIndicesInput, kInitialArenaIndices) + kArenaUnitIndices - 1) / kArenaUnitIndices);
		}

		void PostInputs(std::span<std::uint32_t> a_words)
		{
			const auto& mirror = RenderMirror();
			a_words[kInstanceSlotsInput] = mirror.InstanceSlots();
			a_words[kShapeSlotsInput] = mirror.ShapeSlots();
			a_words[kMeshSlotsInput] = mirror.MeshSlots();
			a_words[kArenaIndicesInput] = mirror.IndexArenaEnd();
		}

		bool Fits(const Draws::NamedVersions& a_sealed, const Mirror& a_mirror, const GrassTables& a_tables)
		{
			const std::uint64_t instances = std::min({ a_sealed.Of(*a_tables.instances).units, a_sealed.Of(*a_tables.owners).units, a_sealed.Of(*a_tables.frame).units,
				a_sealed.Of(*a_tables.visible).units });
			return a_mirror.InstanceSlots() <= instances && a_mirror.ShapeSlots() <= a_sealed.Of(*a_tables.shapes).units &&
			       a_mirror.MeshSlots() <= a_sealed.Of(*a_tables.meshes).units && a_mirror.IndexArenaEnd() <= a_sealed.Of(*a_tables.indexArena).units * kArenaUnitIndices;
		}

		/** @brief The streaming worker asks for the resolution of what grass draws. */
		void PublishViews(Mirror& a_mirror)
		{
			auto views = std::make_shared<TextureFeedback::GrassViews>(std::size_t(a_mirror.BucketSlots()) * kTiers);
			for (std::uint32_t slot = 0; slot < a_mirror.BucketSlots(); ++slot)
				if (const auto* bucket = a_mirror.SlotBucket(slot))
					for (std::uint32_t t = 0; t < kTiers; ++t)
						if (bucket->meshes[t]) {
							auto& published = (*views)[slot * kTiers + t];
							std::ranges::copy(OwnViews(bucket->tiers[t].textures), published.views.begin());
							published.tenancy = bucket->row.flags >> kBucketTenancyShift;
						}
			TextureFeedback::PublishGrassViews(std::move(views));
		}

		// A bucket without its textures is not drawn and is tried again at the next commit.
		void SendChanges(const Draws::NamedVersions& a_sealed, Mirror& a_mirror, GrassTables& a_tables, Draws::LatchedUploads& a_uploads)
		{
			auto& filled = a_tables.filled;
			const auto& instances = a_sealed.Of(*a_tables.instances);
			const auto& owners = a_sealed.Of(*a_tables.owners);
			const auto& shapes = a_sealed.Of(*a_tables.shapes);
			const auto& meshes = a_sealed.Of(*a_tables.meshes);
			if (!filled[0].Holds(instances) || !filled[1].Holds(owners) || !filled[2].Holds(shapes) || !filled[3].Holds(meshes))
				a_mirror.MarkAllChanged();
			for (const std::uint32_t slot : std::exchange(a_tables.unbound, {}))
				a_mirror.MarkBucket(slot);
			FollowRelocatedTextures(a_tables, a_mirror);
			Mirror::Changes changes;
			a_mirror.TakeChanges(changes);
			for (const std::uint32_t slot : changes.shapes) {
				const auto& row = a_mirror.SlotRow(slot);
				a_uploads(a_tables.shapes, &row, sizeof(row), std::uint64_t(slot) * sizeof(ShapeRow));
				const auto& records = a_mirror.SlotInstances(slot);
				if (records.empty())
					continue;
				a_uploads(a_tables.instances, records.data(), records.size() * sizeof(Instance), std::uint64_t(row.firstInstance) * sizeof(Instance));
				const std::vector<std::uint32_t> owner(records.size(), slot);
				a_uploads(a_tables.owners, owner.data(), owner.size() * 4, std::uint64_t(row.firstInstance) * 4);
			}
			for (const std::uint32_t mesh : changes.meshes) {
				const auto& row = a_mirror.MeshSlotRow(mesh);
				Diagnostics::NoteMeshRowSent("grass", mesh, a_mirror.MeshIn(mesh));
				a_uploads(a_tables.meshes, &row, sizeof(row), std::uint64_t(mesh) * sizeof(MeshRow));
			}
			for (const std::uint32_t slot : changes.buckets) {
				const std::uint64_t offset = std::uint64_t(slot) * sizeof(BucketEntry);
				auto* bucket = a_mirror.SlotBucket(slot);
				if (!bucket) {
					const BucketEntry none{};
					a_uploads(a_tables.buckets, &none, sizeof(none), offset);
					continue;
				}
				const bool bound = BindBucket(*bucket);
				if (!SendBucket(*bucket, a_tables, a_uploads, offset) || !bound) {
					a_tables.unbound.push_back(slot);
					++a_tables.unboundBuckets;
				}
			}
			for (std::size_t i = 0; const auto* named : { &instances, &owners, &shapes, &meshes })
				filled[i++].Filled(*named);
			if (!changes.buckets.empty() && TextureStreaming::Enabled())
				PublishViews(a_mirror);
			a_tables.shapesSent += changes.shapes.size();
			a_tables.bucketsSent += changes.buckets.size();
		}

		bool BindCollision(OwnedRow<DrawRow>& a_row)
		{
			static constexpr std::string_view kIds[] = { GrassShared::kCollisionGraphId };
			std::uint32_t index = 0;
			return Extensions::DeclaredTextureIndex(kIds, index) &&
			       a_row.Bind(&DrawRow::collisionIndex, GpuTextures::Binding{ .index = index });
		}

		void BindCollisionMask(OwnedRow<DrawRow>& a_row)
		{
			static constexpr std::string_view kIds[] = { GrassShared::kCollisionTileMaskGraphId };
			std::uint32_t index = 0;
			if (Extensions::DeclaredTextureIndex(kIds, index))
				a_row.Bind(&DrawRow::collisionMaskIndex, GpuTextures::Binding{ .index = index });
			else
				a_row.Unbind(&DrawRow::collisionMaskIndex, DescriptorIndex::Sentinel(~0u));
		}

		bool BindWrapSampler(OwnedRow<DrawRow>& a_row, GrassTables& a_tables)
		{
			auto& sampler = a_tables.wrapSampler;
			if (!sampler) {
				D3D11_SAMPLER_DESC desc{};
				desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
				desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
				desc.MaxLOD = D3D11_FLOAT32_MAX;
				sampler = ShaderBindings::CreateSamplerFromD3D11(desc);
			}
			return a_row.Bind(&DrawRow::wrapSampler, GpuTextures::Binding{ .index = sampler.Index(), .owner = sampler.Owner() });
		}

		bool BindFrameTextures(OwnedRow<DrawRow>& a_row, GrassTables& a_tables)
		{
			if (!BindWrapSampler(a_row, a_tables))
				return false;
			BindCollisionMask(a_row);
			auto* renderer = CS_ENGINE_READ(Renderer, globals::game::renderer);
			const bool engineMask = renderer && Taken(kShadowsOnGrass) != 0.0f;
			auto* mask = engineMask ? reinterpret_cast<ID3D11ShaderResourceView*>(renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kSHADOW_MASK].SRV) : DefaultView(Placeholder::White);
			std::uint32_t maskIndex = 0;
			if (engineMask && Extensions::EngineTargetTextureIndex(mask, Extensions::ShadowMaskGraphTextureIds(), maskIndex)) {
				if (!a_row.Bind(&DrawRow::shadowMaskIndex, GpuTextures::Binding{ .index = maskIndex }))
					return false;
			} else if (!Bind(a_row, &DrawRow::shadowMaskIndex, mask)) {
				return false;
			}
			if (const auto& collision = globals::features::grassCollision.drawn; collision && BindCollision(a_row)) {
				a_row.Plain().collisionOffset[0] = collision->PosOffset.x;
				a_row.Plain().collisionOffset[1] = collision->PosOffset.y;
				a_row.Plain().collisionOrigin = { collision->ArrayOrigin.x, collision->ArrayOrigin.y };
			} else
				a_row.Unbind(&DrawRow::collisionIndex, DescriptorIndex::Sentinel(~0u));
			return true;
		}

		// Every depth commit zeroes the header and both count arrays, so no pass that may not run owns the reset.
		// False when the row draws nothing.
		bool WriteDrawRow(const Draws::NamedVersions& a_sealed, const Mirror& a_mirror, GrassTables& a_tables, Draws::LatchedUploads& a_uploads, bool a_draw,
			std::uint32_t a_frame)
		{
			OwnedRow<DrawRow> owned;
			auto& row = owned.Plain();
			row.instances = DCLF::RefOf(a_sealed.Of(*a_tables.instances));
			row.shapes = DCLF::RefOf(a_sealed.Of(*a_tables.shapes));
			row.buckets = a_tables.bucketsRef;
			row.meshes = DCLF::RefOf(a_sealed.Of(*a_tables.meshes));
			row.owners = DCLF::RefOf(a_sealed.Of(*a_tables.owners));
			row.frame = DCLF::RefOf(a_sealed.Of(*a_tables.frame));
			row.visible = DCLF::RefOf(a_sealed.Of(*a_tables.visible));
			row.light = a_tables.lightRef;
			row.feedback = TextureFeedback::Ref();
			row.indexArena = DCLF::RefOf(a_sealed.Of(*a_tables.indexArena));
			row.windVector[2] = Taken(kWindStrength);
			// The previous time is what the last render drew. New tables start without motion.
			if (const auto last = std::exchange(a_tables.timeFrame, a_frame); last != a_frame) {
				const float now = WindTimeBase();
				a_tables.prevTimeBase = last == ~0u ? now : a_tables.timeBase;
				a_tables.timeBase = now;
				const auto& eye = FrameGlobals::Current().eye;
				a_tables.wind = {};
				a_tables.windy = globals::features::grassCollision.StepSharedWind({ eye[0], eye[1], eye[2] }, a_tables.timeBase - a_tables.prevTimeBase, a_tables.wind);
			}
			WriteWind(a_tables, row);
			row.emissiveScale = EmissiveUnitsOf(FrameGlobals::Current().material.contributors).scale;
			row.timeBase = a_tables.timeBase;
			row.prevTimeBase = a_tables.prevTimeBase;
			row.fadeNow = a_mirror.FadeClock();
			const float fadeIn = Taken(kFadeInTime);
			row.fadeInTimeRcp = fadeIn > 0.0f ? 1.0f / fadeIn : 0.0f;
			SampleLight(row);
			const bool sampled = SampleCull(row) && BindFrameTextures(owned, a_tables);
			if (a_draw && sampled && a_tables.sentInstanceSlots) {
				row.instanceSlots = a_tables.sentInstanceSlots;
				row.shapeSlots = a_tables.sentShapeSlots;
				row.bucketSlots = a_tables.sentBucketSlots;
				row.meshSlots = a_tables.sentMeshSlots;
			}
			a_uploads(a_tables.draw, owned, 0);
			const DrawsHeader header{};
			a_uploads(a_tables.draws, &header, sizeof(header), 0);
			static const std::vector<std::uint32_t> zeroCounts(2 * kMaxDrawSlots, 0u);
			a_uploads(a_tables.draws, zeroCounts.data(), zeroCounts.size() * 4, kCountsOffset);
			return row.instanceSlots != 0;
		}

		// A version made since the last upload holds undefined memory, and a smaller one may have no room for the last sent instances.
		bool HoldsSentRows(const Draws::NamedVersions& a_sealed, const GrassTables& a_tables)
		{
			const auto& filled = a_tables.filled;
			return filled[0].Holds(a_sealed.Of(*a_tables.instances)) && filled[1].Holds(a_sealed.Of(*a_tables.owners)) &&
			       filled[2].Holds(a_sealed.Of(*a_tables.shapes)) && filled[3].Holds(a_sealed.Of(*a_tables.meshes)) &&
			       a_tables.sentInstanceSlots <= std::min(a_sealed.Of(*a_tables.frame).units, a_sealed.Of(*a_tables.visible).units);
		}

		// An outgrown mirror keeps its changes, and the commit draws the last sent state until the tables have grown. False when it draws nothing.
		bool UploadGrass(const Draws::NamedVersions& a_sealed, Mirror& a_mirror, GrassTables& a_tables, Draws::LatchedUploads& a_uploads,
			std::vector<std::shared_ptr<const void>>& a_owners, bool a_owned, std::uint32_t a_frame)
		{
			a_mirror.FollowMoves();
			const bool fits = Fits(a_sealed, a_mirror, a_tables);
			if (fits) {
				for (auto& owner : a_mirror.TakeRetired())
					a_owners.push_back(std::move(owner));
				SendChanges(a_sealed, a_mirror, a_tables, a_uploads);
				a_tables.sentInstanceSlots = a_mirror.InstanceSlots();
				a_tables.sentShapeSlots = a_mirror.ShapeSlots();
				a_tables.sentBucketSlots = a_mirror.BucketSlots();
				a_tables.sentMeshSlots = a_mirror.MeshSlots();
			} else {
				++a_tables.outgrown;
			}
			++a_tables.uploads;
			return WriteDrawRow(a_sealed, a_mirror, a_tables, a_uploads, a_owned && HoldsSentRows(a_sealed, a_tables), a_frame);
		}

		void Commit(const Api::CommitContext& a_commit)
		{
			if (a_commit.kind != Api::CommitKind::Depth)
				return;
			auto* tables = TablesOf(a_commit.scene);
			if (!tables)
				return;
			auto& mirror = RenderMirror();
			const bool owned = IndirectDraws::Get().DrawFamilyOwned(Api::DrawFamily::Grass);
			const bool drawn = UploadGrass(a_commit.adopted, mirror, *tables, *a_commit.latched, a_commit.executionOwners, owned, a_commit.frame);
			// Nothing else draws grass, so this leaves a visible hole.
			if (owned && mirror.InstanceSlots() && !drawn && tables->missedCommits++ < 8)
				logger::warn(
					"[DCLF] grass: frame {}: the depth commit could not draw (tables {} of {} instance slots, {} bucket "
					"slots, {} of {} shape slots, {} of {} mesh slots)",
					a_commit.frame, mirror.InstanceSlots(), a_commit.adopted.Of(*tables->instances).units, mirror.BucketSlots(),
					mirror.ShapeSlots(), a_commit.adopted.Of(*tables->shapes).units, mirror.MeshSlots(), a_commit.adopted.Of(*tables->meshes).units);
		}
	}

	GrassTables* TablesOf(const Draws::SceneBuffers& a_scene)
	{
		return Extensions::SceneResourcesOf<GrassTables>(a_scene, tablesId);
	}

	std::shared_ptr<GrassTables> SharedTablesOf(const Draws::SceneBuffers& a_scene)
	{
		return Extensions::SharedSceneResourcesOf<GrassTables>(a_scene, tablesId);
	}

	float TakenFadeClock()
	{
		return Taken(kFadeClock);
	}

	Api::SceneResourcesId TablesId()
	{
		return tablesId;
	}

	void RegisterTables(Api::InstallContext& a_context)
	{
		gameSlot = a_context.RegisterFrameGlobals({ .name = "grass", .floats = kGameValues, .capture = &CaptureGameValues });
		tablesId = a_context.RegisterSceneResources({ .name = "grass", .setup = &Setup, .require = &Require, .postInputs = &PostInputs, .inputWords = kInputWords });
		a_context.RegisterCommitHook({ .name = "grass", .commit = &Commit });
	}
}
