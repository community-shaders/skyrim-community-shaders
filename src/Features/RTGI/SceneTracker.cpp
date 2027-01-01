#include "SceneTracker.h"

#include "Features/Effects11.h"
#include "Features/InteriorSun.h"
#include "Features/LODBlending.h"
#include "Features/LightLimitFix.h"
#include "Features/LinearLighting.h"
#include "Features/Skin.h"
#include "TruePBR.h"
#include "TruePBR/BSLightingShaderMaterialPBR.h"
#include "TruePBR/BSLightingShaderMaterialPBRLandscape.h"
#include "Utils/ColorSpace.h"
#include "Utils/D3D.h"

namespace RTGIScene
{
	namespace
	{
		constexpr std::uint32_t kMinWalkObjects = 400;  // Minimum objects visited per frame
		constexpr std::uint32_t kWalkFrames = 45;       // Frames in which the whole scene graph is visited
		constexpr double kUrgentWalkMs = 2.0;           // Time budget per frame while the whole scene is new, in place of the object count
		constexpr std::uint32_t kUrgentFrames = 600;    // Maximum duration of that
		constexpr std::uint32_t kTransformShare = 8;    // Interval in frames at which transforms of still objects are checked
		// The top level has the instances of the moving tree, then those of the loose and the still one. Its first nodes are five
		// roots: of what the probes trace, the still tree, the moving tree, the loose tree, and of all three. The other nodes of
		// the trees follow in the order of the instances. A tree of n leaves has n / 8 + n / 64 + ... nodes. Mirrors Bvh.hlsli
		constexpr std::uint32_t kMostMoving = 2048, kMostLoose = 1024, kFirstStill = kMostMoving + kMostLoose;
		constexpr std::uint32_t kMovingNodes = 5, kLooseNodes = kMovingNodes + 256 + 32 + 4, kStillNodes = kLooseNodes + 128 + 16 + 2;
		constexpr std::uint64_t kMovingFrames = 240;             // Frames without movement after which an object counts as still
		constexpr std::uint32_t kUploadBytesPerFrame = 6 << 20;  // Mesh data uploaded per frame
		constexpr std::uint32_t kBakesPerFrame = 96;
		constexpr std::uint32_t kBakedTrianglesPerFrame = 1 << 14;  // At least one object, however large it is
		constexpr std::uint32_t kLoadingBakes = 4;                  // Times these limits until the scene is complete, as surfaces have only rough colours before
		constexpr std::uint32_t kGlowCost = 8;                      // How many triangles without a glow map take as long as one with it
		// Half the side of an effect's planes. Larger effects are as bright in total, but their planes would reach through the
		// wall behind them and light the next room
		constexpr float kLargestPlane = 40.0f;
		constexpr UINT kBakeTextures = 5;  // First texture register of BakeCS.hlsl
		constexpr double kTexturePatienceMs = 10000.0;

		// Broken physics can produce NaN transforms
		bool IsFinite(const RE::NiTransform& a_world)
		{
			float sum = a_world.scale + a_world.translate.x + a_world.translate.y + a_world.translate.z;
			for (const auto& row : a_world.rotate.entry)
				sum += row[0] + row[1] + row[2];
			return std::isfinite(sum);
		}

		bool Placed(const RE::NiTransform& a_world)
		{
			return a_world.scale > 0.0f && IsFinite(a_world);
		}

		// Detached objects are not referenced, as keeping them alive would also keep their lights and effects
		struct SceneEvent
		{
			RE::NiPointer<RE::NiAVObject> attached;
			const RE::BSGeometry* detached = nullptr;
		};

		std::mutex g_eventMutex;
		std::vector<SceneEvent> g_events;
		std::atomic<const RE::NiAVObject*> g_root = nullptr;

		bool Reaches(const RE::NiAVObject* a_object, const RE::NiAVObject* a_root)
		{
			constexpr std::uint32_t kMaxDepth = 64;
			for (std::uint32_t depth = 0; a_object && depth < kMaxDepth; ++depth, a_object = a_object->parent) {
				if (a_object == a_root)
					return true;
			}
			return false;
		}

		void ReportDetached(RE::NiAVObject* a_object)
		{
			if (const auto* geometry = a_object->AsGeometry()) {
				g_events.push_back({ nullptr, geometry });
			} else if (auto* node = a_object->AsNode()) {
				for (auto& child : node->GetChildren()) {
					if (child)
						ReportDetached(child.get());
				}
			}
		}

		// Ignores nodes outside the world, as subtrees are assembled before they are attached to it
		void Report(const RE::NiAVObject* a_parent, RE::NiAVObject* a_child, bool a_attached)
		{
			const auto* root = g_root.load(std::memory_order_relaxed);
			if (!a_child || !root || !Reaches(a_parent, root))
				return;
			std::lock_guard lock(g_eventMutex);
			if (a_attached)
				g_events.push_back({ RE::NiPointer<RE::NiAVObject>(a_child) });
			else
				ReportDetached(a_child);
		}

		// Whether the game draws an object: neither it nor an ancestor is hidden, or a part that a switch node has not chosen
		bool IsShown(const RE::NiAVObject& a_object)
		{
			for (const auto* object = &a_object; object; object = object->parent) {
				if (object->GetFlags().any(RE::NiAVObject::Flag::kHidden))
					return false;
				if (auto* choice = object->parent ? object->parent->AsSwitchNode() : nullptr) {
					const auto index = choice->GetSwitchRuntimeData().index;
					const auto& children = choice->GetChildren();
					if (index < 0 || index >= children.capacity() || children[static_cast<std::uint16_t>(index)].get() != object)
						return false;
				}
			}
			return true;
		}

		RE::NiAVObject* ChildAt(RE::NiNode* a_node, std::uint32_t a_index)
		{
			auto& children = a_node->GetChildren();
			return a_index < children.capacity() ? children[static_cast<std::uint16_t>(a_index)].get() : nullptr;
		}

		struct AttachChild
		{
			static constexpr std::size_t kSlot = 0x35;
			static void thunk(RE::NiNode* a_node, RE::NiAVObject* a_child, bool a_firstAvailable)
			{
				func(a_node, a_child, a_firstAvailable);
				Report(a_node, a_child, true);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct InsertChildAt
		{
			static constexpr std::size_t kSlot = 0x36;
			static void thunk(RE::NiNode* a_node, std::uint32_t a_index, RE::NiAVObject* a_child)
			{
				func(a_node, a_index, a_child);
				Report(a_node, a_child, true);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct DetachChild1
		{
			static constexpr std::size_t kSlot = 0x37;
			static void thunk(RE::NiNode* a_node, RE::NiAVObject* a_child, RE::NiPointer<RE::NiAVObject>& a_out)
			{
				Report(a_node, a_child, false);
				func(a_node, a_child, a_out);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct DetachChild2
		{
			static constexpr std::size_t kSlot = 0x38;
			static void thunk(RE::NiNode* a_node, RE::NiAVObject* a_child)
			{
				Report(a_node, a_child, false);
				func(a_node, a_child);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct DetachChildAt1
		{
			static constexpr std::size_t kSlot = 0x39;
			static void thunk(RE::NiNode* a_node, std::uint32_t a_index, RE::NiPointer<RE::NiAVObject>& a_out)
			{
				Report(a_node, ChildAt(a_node, a_index), false);
				func(a_node, a_index, a_out);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct DetachChildAt2
		{
			static constexpr std::size_t kSlot = 0x3A;
			static void thunk(RE::NiNode* a_node, std::uint32_t a_index)
			{
				Report(a_node, ChildAt(a_node, a_index), false);
				func(a_node, a_index);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// Derived node classes override these but call the base versions, so detouring NiNode covers all of them
		template <class T>
		void InstallHook()
		{
			const REL::Relocation<std::uintptr_t> table{ RE::NiNode::VTABLE[0] };
			stl::detour_thunk<T>(reinterpret_cast<const std::uintptr_t*>(table.address())[T::kSlot]);
		}

		using Clock = std::chrono::steady_clock;

		double MillisecondsSince(Clock::time_point a_start)
		{
			return std::chrono::duration<double, std::milli>(Clock::now() - a_start).count();
		}

		// Adds a value to the key of a material
		std::uint64_t Mix(std::uint64_t a_key, std::uint64_t a_value)
		{
			return std::rotl((a_key ^ a_value) * 0x9E3779B97F4A7C15ull, 29);
		}

		bool IsCharacter(const RE::NiAVObject* a_object)
		{
			const auto* reference = a_object->GetUserData();
			return reference && reference->Is(RE::FormType::ActorCharacter);
		}

		// Trees are skinned only for wind, so they can be traced in their rest pose
		bool IsTree(const RE::NiAVObject* a_object)
		{
			const auto* reference = a_object->GetUserData();
			const auto* base = reference ? reference->GetBaseObject() : nullptr;
			return base && base->Is(RE::FormType::Tree);
		}

		// Meshes posed by their bones: bodies and armour of characters, and objects such as banners
		bool IsPosed(const RE::BSGeometry& a_geometry)
		{
			return a_geometry.GetGeometryRuntimeData().skinInstance && !IsTree(&a_geometry);
		}

		// Packs what the game projects onto an object from above, which is snow, moss, ash or dust: the cosine above which faces
		// are covered, with the average of the shader's noise, and the colour. All have the same texture and their own tint
		std::uint32_t CoverOf(const RE::BSGeometry& a_geometry, const RE::BSLightingShaderProperty& a_property)
		{
			constexpr float kMeanNoise = 0.37f, kMeanTexture = 0.81f;  // Averages of the game's textures
			auto& linearLighting = globals::features::linearLighting;
			const auto& given = a_property.projectedUVParams;  // red: noise amount, green: bias, blue: noise scale, alpha: minimum cosine
			const float steep = std::clamp(given.alpha + (1.0f - given.alpha) * (given.green + given.red * kMeanNoise), 0.0f, 1.0f);
			const auto& tint = a_property.projectedUVColor;
			const bool linear = linearLighting.IsLinearLightingActive();
			auto color = linearLighting.SRGBToWorking({ tint.red, tint.green, tint.blue });
			// Without this setting the game uses the tint alone
			static const auto* textured = RE::GetINISetting("bEnableProjecteUVDiffuseNormals:Display");
			const float mean = !textured || textured->data.b ? kMeanTexture : 1.0f;
			float texture = mean;
			if (linear) {
				// Mirrors ColorManagement::DiffuseToWorking
				const auto curve = linearLighting.GetCommonBufferData();
				const float powered = std::pow(mean, curve.diffuseGamma), scaled = curve.diffuseCurve * powered;
				texture = curve.diffuseWhiteReflectance * scaled / (1.0f - powered + scaled);
			}
			// True PBR has its own rule: the tint is linear already and the material scales it. Mirrors Lighting.hlsl
			const auto* scale = IsMaterialOfType<BSLightingShaderMaterialPBR>(a_property.material) ? &static_cast<const BSLightingShaderMaterialPBR*>(a_property.material)->GetProjectedMaterialBaseColorScale() : globals::features::truePBR.GetHybridMaterialScale(&a_geometry);
			if (scale) {
				constexpr float kLightingScale = 0.65f;  // Mirrors Color::PBRLightingScale
				const auto part = [&](float a_tint, float a_scale) { return linear ? a_tint * std::pow(std::max(a_scale, 0.0f), 2.2f) : a_tint * a_scale * kLightingScale; };
				color = { part(tint.red, (*scale)[0]), part(tint.green, (*scale)[1]), part(tint.blue, (*scale)[2]) };
				if (linearLighting.IsACEScgActive())
					Util::ColorSpace::SRGBGamutToAP1(&color.red);
				texture = linear ? std::pow(mean, 2.2f) : mean;
			}
			const auto part = [&](float a_value, float a_most) { return static_cast<std::uint32_t>(std::sqrt(std::clamp(a_value * texture, 0.0f, 1.0f)) * a_most + 0.5f); };
			// It is normally masked by vertex alpha, but trees store their wind weight there
			const std::uint32_t whole = a_property.flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTreeAnim) ? kInstanceSnowWhole : 0u;
			return kInstanceSnow | whole | static_cast<std::uint32_t>(steep * 511.0f + 0.5f) << kSnowSteepShift |
			       (part(color.red, 31.0f) | part(color.green, 63.0f) << 5 | part(color.blue, 31.0f) << 11) << kSnowColorShift;
		}

		bool IsWater(const RE::BSGeometry& a_geometry)
		{
			const auto* property = a_geometry.GetGeometryRuntimeData().shaderProperty.get();
			return property && property->GetRTTI() == globals::rtti::BSWaterShaderPropertyRTTI.get();
		}

		bool IsParticles(const RE::BSGeometry& a_geometry)
		{
			return a_geometry.GetRTTI() == globals::rtti::NiParticleSystemRTTI.get();
		}

		// Billboards and particle systems face the camera, so they are traced as crossed planes from -1 to 1 that each show
		// their mean light: two upright ones if they only rotate about the vertical, otherwise also a horizontal one. Four
		// triangles around the middle of each plane let it be bright there and dark at its corners
		constexpr std::uint32_t kPlaneVertices = 5, kPlaneTriangles = 4;
		constexpr float kQuadArea = 4.0f;

		std::uint32_t PlanesOf(const RE::BSGeometry& a_geometry)
		{
			using Mode = RE::NiBillboardNode::FaceMode;
			if (IsParticles(a_geometry))
				return 3;
			static const REL::Relocation<const RE::NiRTTI*> billboard{ RE::NiBillboardNode::Ni_RTTI };
			constexpr int kLevels = 3;
			const auto* node = a_geometry.parent;
			for (int i = 0; node && i < kLevels; ++i, node = node->parent) {
				if (node->GetRTTI() != billboard.get())
					continue;
				const auto mode = static_cast<const RE::NiBillboardNode*>(node)->GetMode();
				return mode == Mode::kRotateAboutUp || mode == Mode::kBSRotateAboutUp ? 2 : 3;
			}
			return 0;
		}

		// Average projected area of the crossed planes over all directions
		float PlanesSeen(std::uint32_t a_planes)
		{
			return a_planes == 2 ? 3.04f : 3.62f;
		}

		RE::BSGraphics::TriShape* PlaneShape(std::uint32_t a_planes)
		{
			struct Vertex
			{
				float position[4];
				DirectX::PackedVector::HALF uv[2];
			};
			struct Planes
			{
				std::array<Vertex, 3 * kPlaneVertices> vertices{};
				std::array<std::uint16_t, 3 * 3 * kPlaneTriangles> indices{};
				RE::BSGraphics::TriShape shape{};

				Planes()
				{
					constexpr std::array<std::uint16_t, 3 * kPlaneTriangles> kCorners{ 0, 1, 4, 1, 3, 4, 3, 2, 4, 2, 0, 4 };
					for (std::uint16_t plane = 0; plane < 3; ++plane) {
						for (std::uint16_t corner = 0; corner < kPlaneVertices; ++corner) {
							const bool middle = corner == kPlaneVertices - 1;
							const float u = middle ? 0.5f : static_cast<float>(corner & 1), v = middle ? 0.5f : static_cast<float>(corner >> 1);
							auto& vertex = vertices[plane * kPlaneVertices + corner];
							vertex.position[(plane + 1) % 3] = 2.0f * u - 1.0f;
							vertex.position[(plane + 2) % 3] = 2.0f * v - 1.0f;
							vertex.uv[0] = DirectX::PackedVector::XMConvertFloatToHalf(u);
							vertex.uv[1] = DirectX::PackedVector::XMConvertFloatToHalf(v);
						}
						for (std::uint16_t i = 0; i < kCorners.size(); ++i)
							indices[plane * kCorners.size() + i] = static_cast<std::uint16_t>(plane * kPlaneVertices + kCorners[i]);
					}
					using Layout = RE::BSGraphics::Vertex;
					std::uint64_t description = sizeof(Vertex) / sizeof(float);
					std::memcpy(&shape.vertexDesc, &description, sizeof(description));
					shape.vertexDesc.SetFlag(Layout::VF_VERTEX);
					shape.vertexDesc.SetFlag(Layout::VF_UV);
					shape.vertexDesc.SetAttributeOffset(Layout::VA_TEXCOORD0, offsetof(Vertex, uv));
					shape.rawVertexData = reinterpret_cast<std::uint8_t*>(vertices.data());
					shape.rawIndexData = indices.data();
				}
			};
			static std::array<Planes, 2> planes;
			return &planes[a_planes - 2].shape;
		}

		constexpr float kGameGamma = 1.6f;  // Mirrors GAME_GAMMA in TransferFunctions.hlsli

		// Light in the middle of such a plane relative to its mean. The colour falls off evenly towards the edges, but the light is a power of it
		float PlanePeak()
		{
			const float power = globals::features::linearLighting.IsLinearLightingActive() ? 1.0f : kGameGamma;
			return (power + 1.0f) * (power + 2.0f) * 0.5f;
		}

		// Whether Linear Lighting raises the opacity of an effect to a power. Mirrors its hook of the effect shaders, for the blend modes that AddsLight allows
		bool CurvesOpacity(const RE::BSShaderProperty& a_property, const RE::NiAlphaProperty* a_blend)
		{
			return globals::features::linearLighting.IsLinearLightingActive() && a_property.flags.none(RE::BSShaderProperty::EShaderPropertyFlag::kPremultAlpha) &&
			       a_blend && a_blend->GetAlphaBlending() && a_blend->GetSrcBlendMode() == RE::NiAlphaProperty::AlphaFunction::kSrcAlpha;
		}

		float EffectOpacity(const RE::BSGeometry& a_geometry, const RE::BSShaderProperty& a_property, const RE::BSEffectShaderMaterial& a_material)
		{
			float opacity = a_property.alpha * a_material.baseColor.alpha;
			// Falloff depends on the view angle: use the average, or the facing value for billboards
			if (a_property.flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kFalloff))
				opacity *= std::clamp(PlanesOf(a_geometry) ? a_material.falloffStartOpacity : (a_material.falloffStartOpacity + a_material.falloffStopOpacity) * 0.5f, 0.0f, 1.0f);
			return opacity;
		}

		// Mirror ColorManagement::SceneToLinear and LinearToScene
		float3 ToLinear(const float3& a_color)
		{
			if (globals::features::linearLighting.IsLinearLightingActive())
				return a_color;
			const auto part = [](float a_value) { return std::pow(std::max(a_value, 0.0f), kGameGamma); };
			return { part(a_color.x), part(a_color.y), part(a_color.z) };
		}

		float3 ToScene(const float3& a_light)
		{
			if (globals::features::linearLighting.IsLinearLightingActive())
				return a_light;
			const auto part = [](float a_value) { return std::pow(std::max(a_value, 0.0f), 1.0f / kGameGamma); };
			return { part(a_light.x), part(a_light.y), part(a_light.z) };
		}

		// How Effect.hlsl scales an effect. Mirrors its isFire and isLightSprite
		enum class EffectKind : std::uint8_t
		{
			kBlended,
			kSprite,
			kFire,
			kOther,  // Additive, and keeps its brightness
		};

		EffectKind KindOf(const RE::BSGeometry& a_geometry)
		{
			using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
			const auto& runtime = a_geometry.GetGeometryRuntimeData();
			const auto* blend = runtime.alphaProperty.get();
			if (!blend || !blend->GetAlphaBlending() || blend->GetDestBlendMode() != RE::NiAlphaProperty::AlphaFunction::kOne)
				return EffectKind::kBlended;
			const auto& flags = runtime.shaderProperty->flags;
			const bool soft = flags.any(Flag::kSoftEffect), palettes = flags.all(Flag::kGrayscaleToPaletteColor, Flag::kGrayscaleToPaletteAlpha);
			bool indexed = false;  // Particles that show one frame each of a texture with many
			if (IsParticles(a_geometry)) {
				const auto* particles = static_cast<const RE::NiParticleSystem&>(a_geometry).GetParticlesRuntimeData().particleData.get();
				indexed = particles && particles->GetParticlesRuntimeData().subTextureOffsetsCount;
			}
			if (globals::features::effects11.IsActive()) {
				if ((indexed && !soft) || palettes)
					return EffectKind::kFire;
				return soft && flags.none(Flag::kGrayscaleToPaletteColor, Flag::kGrayscaleToPaletteAlpha) ? EffectKind::kSprite : EffectKind::kOther;
			}
			return (soft ? palettes : indexed) ? EffectKind::kFire : EffectKind::kSprite;
		}

		// Mirrors Color::ParticleEffectMult
		float ParticleScale()
		{
			auto& effects11 = globals::features::effects11;
			if (effects11.IsActive()) {
				const auto data = effects11.GetCommonBufferData();
				return data.Enable ? data.ParticleIntensity : 1.0f;
			}
			const auto& linearLighting = globals::features::linearLighting;
			return linearLighting.IsLinearLightingActive() ? linearLighting.settings.particleEffectMult : 1.0f;
		}

		// Emitted light of an effect without its textures and vertex colours
		float3 EffectColor(const RE::BSGeometry& a_geometry)
		{
			using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
			const auto& runtime = a_geometry.GetGeometryRuntimeData();
			const auto* property = static_cast<const RE::BSEffectShaderProperty*>(runtime.shaderProperty.get());
			const auto* material = static_cast<const RE::BSEffectShaderMaterial*>(property->material);
			const auto* blend = runtime.alphaProperty.get();
			const auto& linearLighting = globals::features::linearLighting;
			const auto color = linearLighting.SRGBToWorking(RE::NiColor{ material->baseColor.red, material->baseColor.green, material->baseColor.blue });
			auto light = material->greyscaleTexture && property->flags.any(Flag::kGrayscaleToPaletteColor) ? float3(1.0f, 1.0f, 1.0f) : float3(color.red, color.green, color.blue);
			const bool byAlpha = blend && blend->GetAlphaBlending() && blend->GetSrcBlendMode() == RE::NiAlphaProperty::AlphaFunction::kSrcAlpha;
			if (byAlpha && !(material->greyscaleTexture && property->flags.any(Flag::kGrayscaleToPaletteAlpha)))
				light *= std::pow(std::max(EffectOpacity(a_geometry, *property, *material), 0.0f), CurvesOpacity(*property, blend) ? kGameGamma : 1.0f);
			light *= std::max(material->baseColorScale, 0.0f);
			// External emittance, animated by the weather, the time of day or a light
			const auto tint = property->emittanceColor ? linearLighting.SRGBToWorking(*property->emittanceColor) : RE::NiColor{ 1.0f, 1.0f, 1.0f };
			const float influence = material->unk81 / 255.0f, scale = KindOf(a_geometry) == EffectKind::kFire ? 1.0f : ParticleScale();
			return light * float3(std::lerp(1.0f, tint.red * scale, influence), std::lerp(1.0f, tint.green * scale, influence), std::lerp(1.0f, tint.blue * scale, influence));
		}

		RE::BSGraphics::TriShape* RendererOf(RE::BSGeometry& a_geometry)
		{
			const auto& runtime = a_geometry.GetGeometryRuntimeData();
			if (!runtime.skinInstance)
				return runtime.rendererData;
			const auto* partition = runtime.skinInstance->skinPartition.get();
			return partition && partition->numPartitions ? partition->partitions[0].buffData : nullptr;
		}

		// Bit mask of the partitions of a skin that are visible
		std::uint32_t ShownParts(RE::NiSkinInstance& a_skin, std::uint32_t a_count)
		{
			auto* dismembered = netimmerse_cast<RE::BSDismemberSkinInstance*>(&a_skin);
			if (!dismembered)
				return ~0u;
			const auto& runtime = dismembered->GetRuntimeData();
			if (!runtime.partitions)
				return ~0u;
			std::uint32_t shown = ~0u;
			for (std::uint32_t i = 0; i < std::min({ a_count, static_cast<std::uint32_t>(std::max(runtime.numPartitions, 0)), 32u }); ++i) {
				if (!runtime.partitions[i].visible)
					shown &= ~(1u << i);
			}
			return shown;
		}

		// Scale and offset of a material's texture coordinates
		float4 TransformOf(const RE::BSShaderProperty& a_property)
		{
			constexpr float4 kNone{ 1.0f, 1.0f, 0.0f, 0.0f };
			const auto &scale = a_property.material->texCoordScale[0], &offset = a_property.material->texCoordOffset[0];
			const float4 transform{ scale.x, scale.y, offset.x, offset.y };
			return std::isfinite(transform.x + transform.y + transform.z + transform.w) ? transform : kNone;
		}

		std::uint64_t MixTransform(std::uint64_t a_key, const float4& a_transform)
		{
			const auto bits = std::bit_cast<std::array<std::uint64_t, 2>>(a_transform);
			return Mix(Mix(a_key, bits[0]), bits[1]);
		}

		// Key of a mesh: the address of its data, and for posed meshes also the visible partitions
		std::uint64_t ShapeOf(RE::BSGeometry& a_geometry, const RE::BSGraphics::TriShape& a_renderer, bool a_posed)
		{
			auto shape = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&a_renderer));
			if (!a_posed)
				return shape;
			auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get();
			if (auto* dynamic = a_geometry.AsDynamicTriShape())
				shape = reinterpret_cast<std::uintptr_t>(dynamic->GetDynamicTrishapeRuntimeData().dynamicData);
			const auto shown = ~ShownParts(*skin, skin->skinPartition->numPartitions);
			return shape ^ (static_cast<std::uint64_t>(shown) * 0x9E3779B97F4A7C15ull & 0xFFFF000000000000ull) ^ 1;
		}

		// The skin does not hold a reference to its skeleton, so the pointer is only valid while it is an ancestor of the mesh
		RE::NiAVObject* SkeletonOf(RE::BSGeometry& a_geometry)
		{
			const auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get();
			return skin && skin->skinData && skin->rootParent && Reaches(&a_geometry, skin->rootParent) ? skin->rootParent : nullptr;
		}

		// The landscape data of the cell and the quarter of it that a geometry draws, or null if it draws something else
		std::pair<const RE::TESObjectLAND::LoadedLandData*, std::uint32_t> LandOf(const RE::BSGeometry& a_geometry)
		{
			std::pair<const RE::TESObjectLAND::LoadedLandData*, std::uint32_t> found{};
			globals::game::tes->ForEachCell([&](RE::TESObjectCELL* a_cell) {
				const auto* land = a_cell ? a_cell->GetRuntimeData().cellLand : nullptr;
				if (!land || !land->loadedData)
					return;
				for (std::uint32_t quarter = 0; quarter < std::size(land->loadedData->mesh); ++quarter) {
					if (land->loadedData->mesh[quarter] && land->loadedData->mesh[quarter] == a_geometry.parent)
						found = { land->loadedData, quarter };
				}
			});
			return found;
		}

		// The game keeps no copy of the landscape's vertices, but the heights, normals, colours and texture weights they are
		// made of. Builds the same mesh from these. Null if the geometry is not landscape
		std::shared_ptr<std::vector<std::uint8_t>> ReadLand(const RE::BSGeometry& a_geometry, MeshSource& a_source)
		{
			constexpr std::uint32_t kSide = 17, kVertices = kSide * kSide, kSteps = kSide - 1, kTriangles = 2 * kSteps * kSteps;
			constexpr float kStep = 128.0f, kHalfCell = kStep * kSteps, kUvStep = 0.75f;
			const auto [land, quarter] = LandOf(a_geometry);
			if (!land || a_source.vertexCount != kVertices)
				return nullptr;
			using Vertex = RE::BSGraphics::Vertex;
			RE::BSGraphics::VertexDesc description;
			std::memcpy(&description, &a_source.descriptor, sizeof(description));
			const auto stride = a_source.Stride();
			auto storage = std::make_shared<std::vector<std::uint8_t>>(stride * kVertices + kTriangles * 3 * sizeof(std::uint16_t));
			// Positions are relative to the middle of the cell
			const float left = quarter & 1 ? 0.0f : -kHalfCell, front = quarter & 2 ? 0.0f : -kHalfCell;
			for (std::uint32_t i = 0; i < kVertices; ++i) {
				auto* vertex = storage->data() + static_cast<std::size_t>(i) * stride;
				const auto x = static_cast<float>(i % kSide), y = static_cast<float>(i / kSide);
				const auto write = [&](std::uint32_t a_offset, const auto& a_value) {
					if (a_offset + sizeof(a_value) <= stride)
						std::memcpy(vertex + a_offset, &a_value, sizeof(a_value));
				};
				write(0, float3(left + x * kStep, front + y * kStep, land->heights[quarter][i]));
				if (description.HasFlag(Vertex::VF_UV))
					write(description.GetAttributeOffset(Vertex::VA_TEXCOORD0), std::array{ DirectX::PackedVector::XMConvertFloatToHalf(x * kUvStep), DirectX::PackedVector::XMConvertFloatToHalf(y * kUvStep) });
				if (description.HasFlag(Vertex::VF_NORMAL)) {
					const auto& normal = land->normals[quarter][i];
					const auto pack = [](std::int8_t a_value) { return static_cast<std::uint8_t>(a_value + 128); };
					write(description.GetAttributeOffset(Vertex::VA_NORMAL), std::array<std::uint8_t, 4>{ pack(normal.x), pack(normal.y), pack(normal.z), 0 });
				}
				if (description.HasFlag(Vertex::VF_COLORS)) {
					const auto* color = reinterpret_cast<const std::uint8_t*>(land->colors[quarter][i]);
					write(description.GetAttributeOffset(Vertex::VA_COLOR), std::array<std::uint8_t, 4>{ color[0], color[1], color[2], 255 });
				}
				if (description.HasFlag(Vertex::VF_LANDDATA)) {
					// The first layer covers what the others leave
					const auto* shares = reinterpret_cast<const std::uint8_t*>(land->percents[quarter][i]);
					const int others = std::accumulate(shares, shares + std::size(land->percents[quarter][i]), 0);
					write(description.GetAttributeOffset(Vertex::VA_LANDDATA), std::array<std::uint8_t, 8>{ static_cast<std::uint8_t>(std::max(255 - others, 0)), shares[0], shares[1], shares[2], shares[3], shares[4], 0, 0 });
				}
			}
			auto* index = reinterpret_cast<std::uint16_t*>(storage->data() + static_cast<std::size_t>(stride) * kVertices);
			for (std::uint32_t y = 0; y < kSteps; ++y)
				for (std::uint32_t x = 0; x < kSteps; ++x) {
					// The diagonal alternates like the colours of a chessboard
					const auto a = static_cast<std::uint16_t>(y * kSide + x), b = static_cast<std::uint16_t>(a + 1), c = static_cast<std::uint16_t>(a + kSide), d = static_cast<std::uint16_t>(c + 1);
					const auto corners = (x + y) % 2 ? std::array{ c, a, b, b, d, c } : std::array{ d, c, a, a, b, d };
					index = std::ranges::copy(corners, index).out;
				}
			a_source.vertices = storage->data();
			a_source.indices = reinterpret_cast<const std::uint16_t*>(storage->data() + static_cast<std::size_t>(stride) * kVertices);
			a_source.triangleCount = kTriangles;
			return storage;
		}

		// Whether Havok moves the object, as it does clutter, weapons and dropped items, or whether it is an arrow or a spell in
		// flight. Doors and mill wheels are animated, so they are scenery
		bool IsPhysical(const RE::NiAVObject& a_object)
		{
			if (const auto* reference = a_object.GetUserData(); reference && reference->GetFormType() >= RE::FormType::ProjectileMissile && reference->GetFormType() <= RE::FormType::ProjectileBarrier)
				return true;
			for (const auto* object = &a_object; object; object = object->parent) {
				const auto* collision = object->collisionObject ? object->collisionObject->AsBhkNiCollisionObject() : nullptr;
				if (!collision)
					continue;
				auto* body = collision->body ? collision->body->AsBhkRigidBody() : nullptr;
				const auto* entity = body ? static_cast<const RE::hkpRigidBody*>(body->referencedObject.get()) : nullptr;
				if (!entity)
					return false;
				using Motion = RE::hkpMotion::MotionType;
				const auto type = entity->motion.type.get();
				return type == Motion::kDynamic || type == Motion::kSphereInertia || type == Motion::kBoxInertia || type == Motion::kThinBoxInertia;
			}
			return false;
		}

		// Skinned meshes are placed in their rest pose. A mod may have removed the skin since the last walk
		RE::NiTransform WorldOf(RE::BSGeometry& a_geometry, const RE::NiAVObject* a_skeleton)
		{
			const auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get();
			if (!a_skeleton || !skin || !skin->skinData)
				return a_geometry.world;
			return a_skeleton->world * skin->skinData->rootParentToSkin.Invert();
		}

		using BakedCorners = std::array<std::uint32_t, 3>;  // An element of RTGI::Samples in Bvh.hlsli: one value per corner of a triangle

		struct alignas(16) BakeConstants
		{
			std::uint32_t firstVertex;
			std::uint32_t firstTriangle;
			std::uint32_t triangleCount;
			std::uint32_t firstSample;
			std::uint32_t firstGlow;
			std::uint32_t textureCount;
			std::uint32_t vertexColors;
			std::uint32_t vertexAlpha;
			float uvDensity;
			std::uint32_t alphaTested;
			float alphaThreshold;
			std::uint32_t modelNormals;
			std::uint32_t effect;
			std::uint32_t textureAlpha;
			std::uint32_t paletteColor;
			std::uint32_t paletteAlpha;
			float paletteRow;
			float paletteAlphaRow;
			std::uint32_t linearTextures;
			std::uint32_t pointCount;
			std::uint32_t physical;
			std::uint32_t tint;
			float colorScale;
			std::uint32_t curvedAlpha;
			float4 uvTransform;
			std::array<float4, 16> pointPlaces;
			std::array<float4, 16> pointTints;
		};

		template <class T>
		void UploadDynamic(std::unique_ptr<StructuredBuffer>& a_buffer, std::uint32_t& a_capacity, const std::vector<T>& a_data, const char* a_name)
		{
			const auto count = static_cast<std::uint32_t>(a_data.size());
			if (!a_buffer || a_capacity < count) {
				constexpr std::uint32_t kMinCapacity = 4096;
				a_capacity = std::max(count + count / 2, kMinCapacity);
				a_buffer = MakeStructuredBuffer(sizeof(T), a_capacity, a_name, false, true);
			}
			a_buffer->UpdatePartial(a_data.data(), a_data.size() * sizeof(T));
		}

		// Replaces a buffer that is too small. The contents are lost
		template <class T>
		void Reserve(std::unique_ptr<StructuredBuffer>& a_buffer, std::uint32_t& a_capacity, std::uint32_t a_count, const char* a_name)
		{
			if (a_buffer && a_capacity >= a_count)
				return;
			a_capacity = a_count + a_count / 2;
			a_buffer = MakeStructuredBuffer(sizeof(T), a_capacity, a_name, false, false);
		}
	}

	void SceneTracker::InstallHooks()
	{
		InstallHook<AttachChild>();
		InstallHook<InsertChildAt>();
		InstallHook<DetachChild1>();
		InstallHook<DetachChild2>();
		InstallHook<DetachChildAt1>();
		InstallHook<DetachChildAt2>();
		logger::info("[RTGI] Installed scene graph hooks");
	}

	SceneTracker::SceneTracker()
	{
		nodePool = std::make_unique<BufferPool>("RTGI::Nodes", static_cast<std::uint32_t>(sizeof(BvhNode)), 1u << 19, true);
		trianglePool = std::make_unique<BufferPool>("RTGI::Triangles", static_cast<std::uint32_t>(sizeof(BvhTriangle)), 1u << 20, true);
		vertexPool = std::make_unique<BufferPool>("RTGI::Vertices", static_cast<std::uint32_t>(sizeof(BakeVertex)), 1u << 20, false);
		samplePool = std::make_unique<BufferPool>("RTGI::Samples", static_cast<std::uint32_t>(sizeof(BakedCorners)), 1u << 20, true);
		skinPool = std::make_unique<BufferPool>("RTGI::Skin", static_cast<std::uint32_t>(sizeof(SkinVertex)), 1u << 17, false);
		bakeConstants = std::make_unique<ConstantBuffer>(ConstantBufferDesc<BakeConstants>(), "RTGI::BakeCB");
		poseConstants = std::make_unique<ConstantBuffer>(ConstantBufferDesc<DirectX::XMUINT4>(), "RTGI::PoseCB");
		workers = std::make_unique<Workers>(std::clamp(std::thread::hardware_concurrency() / 4, 2u, 4u));
	}

	std::array<ID3D11ShaderResourceView*, 6> SceneTracker::Views() const
	{
		return { sceneNodes ? sceneNodes->SRV() : nullptr, sceneInstances ? sceneInstances->SRV() : nullptr, nodePool->SRV(), trianglePool->SRV(), samplePool->SRV(), glowBuffer ? glowBuffer->SRV() : nullptr };
	}

	bool SceneTracker::AllBuilt() const
	{
		return walkIndex > resetWalk + 1 && !pendingMeshes && !statistics.pendingBakes;
	}

	void SceneTracker::Retire(RE::NiPointer<RE::NiRefObject> a_object)
	{
		if (a_object)
			retired.push_back(std::move(a_object));
	}

	void SceneTracker::Retire(Instance& a_instance)
	{
		Retire(a_instance.geometry);
		Retire(a_instance.skeleton);
		Retire(a_instance.partition);
		for (const auto& texture : a_instance.material.textures)
			Retire(texture);
	}

	void SceneTracker::Leave()
	{
		if (thread != GetCurrentThreadId())
			return;
		Stop();
		retired.clear();
	}

	void SceneTracker::EndFrame()
	{
		// Loading screens are presented by a thread of their own, while the main thread loads the cell. The last reference to
		// an object of the game must not be released there
		if (thread != GetCurrentThreadId())
			return;
		if (!std::exchange(updated, false)) {
			{
				std::lock_guard lock(resultMutex);
				std::erase_if(meshResults, [&](const MeshResult& a_result) {
					if (a_result.generation == generation)
						return false;
					Retire(a_result.geometry);
					Retire(a_result.partition);
					return true;
				});
			}
			std::vector<SceneEvent> events;
			{
				std::lock_guard lock(g_eventMutex);
				for (auto& event : g_events) {
					if (event.attached)
						events.push_back(std::move(event));
				}
				std::erase_if(g_events, [](const SceneEvent& a_event) { return !a_event.detached; });
			}
			if (!events.empty())
				urgentFrames = kUrgentFrames;
		}
		retired.clear();
	}

	void SceneTracker::ForgetColors()
	{
		for (auto& [key, entry] : colors)
			entry->baked = entry->partial = false;
		discontinuity = true;
		settled = false;
		lastUnbaked = stillRequests;
	}

	void SceneTracker::Stop()
	{
		// Without a root the hooks report nothing, and the next update starts over
		if (g_root.exchange(nullptr))
			Reset();
	}

	void SceneTracker::Reset()
	{
		// Nothing is traced until a new still tree arrives, so all samples can be freed
		stillReceived = std::numeric_limits<std::uint64_t>::max();
		FreeReleased();
		for (auto& instance : instances) {
			ReleaseData(instance);
			Retire(instance);
		}
		for (auto& mesh : meshes | std::views::values)
			mesh->until = 0;
		for (const auto& visit : walkStack)
			Retire(visit);
		instances.clear();
		instanceOf.clear();
		stillReceived = stillRequests;
		glowing.assign(1, nullptr);
		freeGlows.clear();
		meshOf.clear();
		shapeUses.clear();
		walkStack.clear();
		portalObjects.clear();
		rooms.clear();
		waiting.clear();
		waitingDirty = false;
		{
			std::lock_guard lock(g_eventMutex);
			for (const auto& event : g_events)
				Retire(event.attached);
			g_events.clear();
		}
		++generation;
		resetWalk = ++walkIndex;
		pendingMeshes = 0;
		stillDirty = true;
		discontinuity = true;
		settled = false;
		urgentFrames = kUrgentFrames;
		statistics.placed = 0;
		statistics.moving = 0;
		statistics.loose = 0;
		statistics.posedMeshes = 0;
	}

	void SceneTracker::Update(const BakeShaders& a_shaders, ID3D11SamplerState* a_sampler, bool a_loose)
	{
		const auto start = Clock::now();
		++frame;
		updated = true;
		followsLoose = a_loose;
		thread = GetCurrentThreadId();
		const auto* tes = globals::game::tes;
		const auto* root = RE::Main::WorldRootNode();
		if (!tes || !root)
			return;

		// Another worldspace or interior replaces the whole scene
		const void* place = tes->interiorCell ? static_cast<const void*>(tes->interiorCell) : tes->GetRuntimeData2().worldSpace;
		if (g_root.load() != root || place != currentPlace) {
			g_root = root;
			currentPlace = place;
			Reset();
		}
		ReadPortals();
		DrainEvents();
		Walk();
		UpdateTransforms();
		ReceiveMeshes();
		AssignData();
		Bake(a_shaders, a_sampler);
		ReceiveStill();
		RequestStill();
		UpdateGlows();

		statistics.meshes = static_cast<std::uint32_t>(meshes.size());
		statistics.triangles = trianglePool->Used();
		statistics.pendingMeshes = pendingMeshes;
		statistics.bytes = nodePool->Bytes() + trianglePool->Bytes() + vertexPool->Bytes() + samplePool->Bytes() + skinPool->Bytes();
		const auto elapsed = static_cast<float>(MillisecondsSince(start));
		statistics.cpuMs = std::lerp(statistics.cpuMs, elapsed, 0.05f);
		statistics.cpuPeakMs = std::max(statistics.cpuPeakMs * 0.995f, elapsed);
	}

	void SceneTracker::DrainEvents()
	{
		std::vector<SceneEvent> events;
		{
			std::lock_guard lock(g_eventMutex);
			events.swap(g_events);
		}
		const auto* tes = globals::game::tes;
		const auto* root = g_root.load();
		std::vector<RE::NiPointer<RE::NiAVObject>> stack;
		for (const auto& event : events) {
			if (event.detached) {
				// Objects may only have moved to another parent
				if (const auto it = instanceOf.find(event.detached); it != instanceOf.end() && !InScene(event.detached))
					Remove(it->second);
				continue;
			}
			Retire(event.attached);
			if (Reaches(event.attached.get(), root)) {
				// The walk skips hidden subtrees and starts at objRoot
				if (!IsShown(*event.attached) || !Reaches(event.attached.get(), tes->objRoot))
					continue;
				stack.push_back(event.attached);
				while (!stack.empty()) {
					const auto visit = std::move(stack.back());
					stack.pop_back();
					VisitObject(visit, stack);
					Retire(visit);
				}
			}
		}
	}

	namespace
	{
		// In cells with room bounds, objects that span several rooms have no parent and are only listed in the portal graph
		template <class Visit>
		void ForEachPortalObject(Visit&& a_visit)
		{
			globals::game::tes->ForEachCell([&](RE::TESObjectCELL* a_cell) {
				const auto* loaded = a_cell ? a_cell->GetRuntimeData().loadedData : nullptr;
				const auto* graph = loaded ? loaded->portalGraph.get() : nullptr;
				if (!graph)
					return;
				for (const auto* list : { &graph->alwaysRenderChildren, &graph->pendingAlwaysRenderAdds })
					for (const auto& object : *list) {
						if (object && !object->parent)
							a_visit(object);
					}
			});
		}
	}

	void SceneTracker::ReadPortals()
	{
		portalObjects.clear();
		ForEachPortalObject([&](const RE::NiPointer<RE::NiAVObject>& a_object) { portalObjects.push_back(a_object.get()); });
	}

	std::uint8_t SceneTracker::RoomOf(RE::BSGeometry& a_geometry)
	{
		const auto* node = LightLimitFix::GetParentRoomNode(&a_geometry);
		if (!node)
			return 0;
		const auto known = std::ranges::find(rooms, node);
		// Objects of further rooms count as outside of any, where all lights reach them
		if (known == rooms.end() && rooms.size() + 1 == BvhInstance::kRooms)
			return 0;
		const auto index = known - rooms.begin();
		if (known == rooms.end())
			rooms.push_back(node);
		return static_cast<std::uint8_t>(index + 1);
	}

	bool SceneTracker::InScene(const RE::NiAVObject* a_object) const
	{
		while (a_object->parent)
			a_object = a_object->parent;
		return a_object == g_root.load() || std::ranges::contains(portalObjects, a_object);
	}

	void SceneTracker::PushRoots()
	{
		if (auto* root = globals::game::tes->objRoot)
			walkStack.emplace_back(root);
		ForEachPortalObject([&](const RE::NiPointer<RE::NiAVObject>& a_object) {
			VisitObject(a_object, walkStack);
			Retire(a_object);
		});
	}

	void SceneTracker::Walk()
	{
		const auto start = Clock::now();
		const bool urgent = urgentFrames != 0;
		if (urgent)
			--urgentFrames;
		if (walkStack.empty()) {
			PushRoots();
			walkedObjects = 0;
		}
		const auto share = std::max(kMinWalkObjects, lastWalked / kWalkFrames);
		constexpr std::uint32_t kClockInterval = 32;
		std::uint32_t walked = 0;
		while (!walkStack.empty()) {
			if (urgent ? walked % kClockInterval == kClockInterval - 1 && MillisecondsSince(start) > kUrgentWalkMs : walked >= share)
				break;
			const auto visit = std::move(walkStack.back());
			walkStack.pop_back();
			++walked;
			// Skips subtrees that were detached since they were pushed
			if (InScene(visit.get()))
				VisitObject(visit, walkStack);
			Retire(visit);
		}
		walkedObjects += walked;
		if (!walkStack.empty())
			return;
		lastWalked = walkedObjects;
		// Hidden objects were not visited, but stay known
		const auto below = [&, root = globals::game::tes->objRoot](const RE::NiAVObject* a_object) {
			for (; a_object; a_object = a_object->parent) {
				if (a_object == root || (!a_object->parent && std::ranges::contains(portalObjects, a_object)))
					return true;
			}
			return false;
		};
		for (std::size_t i = instances.size(); i-- > 0;) {
			if ((instances[i].walk != walkIndex && !below(instances[i].geometry.get())) || (instances[i].loose && !followsLoose))
				Remove(i);
		}
		++walkIndex;
		if (settled)
			urgentFrames = 0;
	}

	void SceneTracker::VisitObject(const RE::NiPointer<RE::NiAVObject>& a_visit, std::vector<RE::NiPointer<RE::NiAVObject>>& a_stack)
	{
		auto* object = a_visit.get();
		if (object->GetFlags().any(RE::NiAVObject::Flag::kHidden))
			return;
		if (auto* geometry = object->AsGeometry()) {
			VisitGeometry(*geometry);
			return;
		}
		auto* node = object->AsNode();
		if (!node)
			return;
		auto& children = node->GetChildren();
		if (auto* choice = object->AsSwitchNode()) {
			const auto index = choice->GetSwitchRuntimeData().index;
			if (index >= 0 && index < children.capacity() && children[static_cast<std::uint16_t>(index)])
				a_stack.push_back(children[static_cast<std::uint16_t>(index)]);
			return;
		}
		for (auto& child : children) {
			if (child)
				a_stack.emplace_back(child);
		}
	}

	bool SceneTracker::Accepts(RE::BSGeometry& a_geometry, bool a_posed, bool a_known, std::uint32_t& a_flags)
	{
		using Type = RE::BSGeometry::Type;
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		switch (a_geometry.GetType().get()) {
		case Type::kTriShape:
		case Type::kMeshLODTriShape:
		case Type::kLODMultiIndexTriShape:
		case Type::kMultiIndexTriShape:
		case Type::kSubIndexTriShape:
		case Type::kSubIndexLandTriShape:
			break;
		case Type::kDynamicTriShape:
			if (a_posed)
				break;
			return false;
		default:
			return false;
		}
		const auto& runtime = a_geometry.GetGeometryRuntimeData();
		if (!runtime.shaderProperty || !RendererOf(a_geometry))
			return false;
		const auto* property = runtime.shaderProperty.get();
		if (IsWater(a_geometry)) {
			// The game's ripples are a plane that follows the player at the height of the nearest water, even where that is under ground. The
			// water itself covers the same places
			if (!property->material || runtime.skinInstance || static_cast<const RE::BSWaterShaderProperty*>(property)->waterFlags.any(RE::BSWaterShaderProperty::WaterFlag::kDisplacement))
				return false;
			// Fog of the game's water shader: fully opaque at depth, fading in over range with an exponent
			const auto& water = *static_cast<const RE::BSWaterShaderMaterial*>(property->material);
			const float depth = water.aboveWaterFogDistFar, range = water.unk15C, power = water.unk160;
			const auto pack = [](float a_value, float a_most) { return a_value > 1.0f ? static_cast<std::uint32_t>(std::min(a_value, a_most)) : 1u; };
			constexpr float kRangeSteps = 24.0f, kPowerSteps = 8.0f;  // Mirrors WaterDepth in Bvh.hlsli
			a_flags |= kInstanceWater | pack(depth, 65535.0f) << kWaterDepthShift | pack(range / std::max(depth, 1.0f) * kRangeSteps + 0.5f, 31.0f) << kWaterRangeShift |
			           pack(power * kPowerSteps + 0.5f, 31.0f) << kWaterPowerShift;
			return true;
		}
		// Only the lighting shader draws opaque lit surfaces. Grass, sky and effects use other shaders
		if (property->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get())
			return false;
		if (property->flags.any(Flag::kDecal, Flag::kDynamicDecal, Flag::kRefraction, Flag::kTempRefraction, Flag::kBillboard))
			return false;
		// Scripts and mods hide parts through the opacity of the material. Lower for known objects, as an opacity that is
		// animated around the limit would make them flicker
		constexpr float kMinAlpha = 0.5f, kKeptAlpha = 0.3f;
		const auto* base = static_cast<const RE::BSLightingShaderMaterialBase*>(property->material);
		if (!base || property->alpha * base->materialAlpha < (a_known ? kKeptAlpha : kMinAlpha))
			return false;
		// Neither has an inside that a probe could be in
		if (property->flags.any(Flag::kTwoSided))
			a_flags |= kInstanceHollow;
		if (const auto* alpha = runtime.alphaProperty.get()) {
			if (alpha->GetAlphaTesting())
				a_flags |= kInstanceHollow;
			else if (alpha->GetAlphaBlending())
				return false;
		}
		const bool pane = globals::features::interiorSun.IsMappedPane(a_geometry);
		if (property->flags.any(Flag::kProjectedUV) && (!pane || property->flags.any(Flag::kSnow)))
			a_flags |= CoverOf(a_geometry, static_cast<const RE::BSLightingShaderProperty&>(*property));
		else if (pane)
			a_flags |= kInstancePane;
		return true;
	}

	// Whether an effect emits light: additive effects and flames do, lit ones such as smoke and clouds do not. Those already
	// traced stay when their opacity or brightness is animated below the limits, as they would flicker otherwise
	bool SceneTracker::AddsLight(RE::BSGeometry& a_geometry, bool a_known)
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		using Blend = RE::NiAlphaProperty::AlphaFunction;
		constexpr float kMinAlpha = 0.05f, kMinOpacity = 0.5f;
		const auto& runtime = a_geometry.GetGeometryRuntimeData();
		const auto* property = runtime.shaderProperty.get();
		if (IsParticles(a_geometry) && !static_cast<const RE::NiParticleSystem&>(a_geometry).GetParticlesRuntimeData().particleData)
			return false;
		if (!property || runtime.skinInstance || (!IsParticles(a_geometry) && (a_geometry.GetType().get() != RE::BSGeometry::Type::kTriShape || !runtime.rendererData)))
			return false;
		if (property->GetRTTI() != globals::rtti::BSEffectShaderPropertyRTTI.get() || !property->material || (!a_known && property->alpha < kMinAlpha))
			return false;
		if (property->flags.any(Flag::kDecal, Flag::kDynamicDecal, Flag::kRefraction, Flag::kTempRefraction, Flag::kEffectLighting))
			return false;
		const auto* alpha = runtime.alphaProperty.get();
		if (!alpha || !alpha->GetAlphaBlending())
			return true;
		// Only additive and alpha blending can add light. Other blend modes just tint the background
		const auto source = alpha->GetSrcBlendMode(), behind = alpha->GetDestBlendMode();
		// Alpha blended effects count as emissive if their colour scale is above 1, as for flames but not dust or spray, and
		// they are not coloured by the weather. Faint ones are skipped, as they add almost no light
		if (behind == Blend::kInvSrcAlpha) {
			const auto* material = static_cast<const RE::BSEffectShaderMaterial*>(property->material);
			if (property->flags.any(Flag::kExternalEmittance) || (!a_known && (material->baseColorScale <= 1.0f || property->alpha * material->baseColor.alpha < kMinOpacity)))
				return false;
		}
		if ((source != Blend::kOne && source != Blend::kSrcAlpha) || (behind != Blend::kOne && behind != Blend::kInvSrcAlpha))
			return false;
		return !globals::features::lightLimitFix.IsReplacedByLight(a_geometry);
	}

	SceneTracker::Material SceneTracker::ReadEffect(const RE::BSGeometry& a_geometry)
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		using Blend = RE::NiAlphaProperty::AlphaFunction;
		const auto& runtime = a_geometry.GetGeometryRuntimeData();
		const auto* property = runtime.shaderProperty.get();
		const auto* base = static_cast<const RE::BSEffectShaderMaterial*>(property->material);
		const auto* blend = runtime.alphaProperty.get();
		Material material;
		material.effect = true;
		material.color = 0;
		material.vertexColors = property->flags.any(Flag::kVertexColors);
		material.vertexAlpha = property->flags.any(Flag::kVertexAlpha);
		material.textureAlpha = blend && blend->GetAlphaBlending() && blend->GetSrcBlendMode() == Blend::kSrcAlpha;
		material.curvedAlpha = CurvesOpacity(*property, blend);
		material.paletteColor = base->greyscaleTexture && property->flags.any(Flag::kGrayscaleToPaletteColor);
		material.paletteAlpha = material.textureAlpha && base->greyscaleTexture && property->flags.any(Flag::kGrayscaleToPaletteAlpha);
		material.textures[material.textureCount++] = base->sourceTexture;
		if (material.paletteColor || material.paletteAlpha)
			material.textures[material.textureCount++] = base->greyscaleTexture;

		if (material.paletteColor)
			material.paletteRow = std::clamp(base->baseColor.red, 0.0f, 1.0f);
		if (material.paletteAlpha)
			material.paletteAlphaRow = std::clamp(EffectOpacity(a_geometry, *property, *base), 0.0f, 1.0f);

		material.key = 1ull << 14 | static_cast<std::uint64_t>(material.vertexColors) | static_cast<std::uint64_t>(material.vertexAlpha) << 1 |
		               static_cast<std::uint64_t>(material.textureAlpha) << 2 | static_cast<std::uint64_t>(material.paletteColor) << 3 |
		               static_cast<std::uint64_t>(material.paletteAlpha) << 4 | static_cast<std::uint64_t>(material.curvedAlpha) << 5;
		// The baked colours of the planes depend on the billboard's mesh
		if (PlanesOf(a_geometry) && !IsParticles(a_geometry))
			material.key = Mix(material.key, reinterpret_cast<std::uintptr_t>(runtime.rendererData));
		// Palettes are often animated, so each of these effects has its own baked colours. VisitGeometry requests a new
		// bake when the mean of the palette row changes
		if (material.paletteColor || material.paletteAlpha)
			material.key = Mix(material.key, reinterpret_cast<std::uintptr_t>(&a_geometry));
		for (std::uint32_t i = 0; i < material.textureCount; ++i)
			material.key = Mix(material.key, reinterpret_cast<std::uintptr_t>(material.textures[i].get()));
		material.uvTransform = TransformOf(*property);
		return material;
	}

	std::shared_ptr<const SceneTracker::BillboardShape> SceneTracker::ReadShape(RE::BSGeometry& a_geometry)
	{
		using Vertex = RE::BSGraphics::Vertex;
		auto* triangles = a_geometry.AsTriShape();
		const auto* renderer = a_geometry.GetGeometryRuntimeData().rendererData;
		if (!renderer->rawVertexData || !renderer->rawIndexData)
			return nullptr;
		std::uint64_t descriptor;
		std::memcpy(&descriptor, &renderer->vertexDesc, sizeof(descriptor));
		auto description = renderer->vertexDesc;
		const auto stride = static_cast<std::uint32_t>(descriptor & 0xF) * 4;
		const auto uvOffset = description.GetAttributeOffset(Vertex::VA_TEXCOORD0), colorOffset = description.GetAttributeOffset(Vertex::VA_COLOR);
		const bool hasUv = description.HasFlag(Vertex::VF_UV) && uvOffset + 4 <= stride, hasColor = description.HasFlag(Vertex::VF_COLORS) && colorOffset + 4 <= stride;
		const auto& counts = triangles->GetTrishapeRuntimeData();
		if (stride < 12 || !hasUv)
			return nullptr;

		struct Corner
		{
			float3 position;
			float2 uv;
			float4 tint{ 1.0f, 1.0f, 1.0f, 1.0f };
		};
		const auto read = [&](std::uint16_t a_index) {
			Corner corner;
			const auto* vertex = renderer->rawVertexData + static_cast<std::size_t>(a_index) * stride;
			std::memcpy(&corner.position, vertex, sizeof(float3));
			std::array<std::uint16_t, 2> uv;
			std::memcpy(uv.data(), vertex + uvOffset, sizeof(uv));
			corner.uv = { DirectX::PackedVector::XMConvertHalfToFloat(uv[0]), DirectX::PackedVector::XMConvertHalfToFloat(uv[1]) };
			if (hasColor) {
				const auto* color = vertex + colorOffset;
				corner.tint = float4(color[0], color[1], color[2], color[3]) / 255.0f;
			}
			return corner;
		};
		struct Face
		{
			std::array<Corner, 3> corners;
			float until;  // Cumulative area up to and including this face
		};
		std::vector<Face> faces;
		faces.reserve(counts.triangleCount);
		float area = 0.0f, uvArea = 0.0f;
		float3 seen;
		for (std::uint32_t i = 0; i < counts.triangleCount; ++i) {
			const auto* indices = renderer->rawIndexData + static_cast<std::size_t>(i) * 3;
			if (std::max({ indices[0], indices[1], indices[2] }) >= counts.vertexCount)
				continue;
			Face face{ { read(indices[0]), read(indices[1]), read(indices[2]) }, 0.0f };
			const auto& [a, b, c] = face.corners;
			const float3 cross = (b.position - a.position).Cross(c.position - a.position) * 0.5f;
			const float2 du = b.uv - a.uv, dv = c.uv - a.uv;
			const float size = cross.Length(), uvSize = std::abs(du.x * dv.y - du.y * dv.x) * 0.5f;
			if (!(size > 0.0f) || !std::isfinite(size + uvSize))
				continue;
			area += size;
			uvArea += uvSize;
			seen += float3(std::abs(cross.x), std::abs(cross.y), std::abs(cross.z));
			face.until = area;
			faces.push_back(face);
		}
		if (faces.empty())
			return nullptr;

		auto shape = std::make_shared<BillboardShape>();
		shape->area = std::max({ seen.x, seen.y, seen.z });
		const float side = std::min(std::sqrt(uvArea / BillboardShape::kPoints), 1.0f);
		for (std::uint32_t i = 0; i < BillboardShape::kPoints; ++i) {
			const float at = area * (i + 0.5f) / BillboardShape::kPoints;
			const auto& face = *std::ranges::lower_bound(faces, at, {}, [](const Face& a_face) { return a_face.until; });
			// Low discrepancy barycentric coordinates
			float u = std::fmod(0.5f + i * 0.7548777f, 1.0f), v = std::fmod(0.5f + i * 0.5698403f, 1.0f);
			if (u + v > 1.0f) {
				u = 1.0f - u;
				v = 1.0f - v;
			}
			const auto& [a, b, c] = face.corners;
			const float2 uv = a.uv * (1.0f - u - v) + b.uv * u + c.uv * v;
			shape->places[i] = { uv.x, uv.y, side, 0.0f };
			shape->tints[i] = a.tint * (1.0f - u - v) + b.tint * u + c.tint * v;
		}
		return shape;
	}

	SceneTracker::Material SceneTracker::ReadMaterial(RE::BSGeometry& a_geometry, const Material* a_known)
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		using Feature = RE::BSShaderMaterial::Feature;
		const auto* property = a_geometry.GetGeometryRuntimeData().shaderProperty.get();
		Material material;
		if (IsWater(a_geometry)) {
			const auto* water = static_cast<const RE::BSWaterShaderMaterial*>(property->material);
			const auto pack = [](const RE::NiColor& a_color) {
				const auto color = globals::features::linearLighting.SRGBToWorking(a_color);
				const auto part = [](float a_value) { return static_cast<std::uint32_t>(std::sqrt(std::clamp(a_value, 0.0f, 1.0f)) * 255.0f + 0.5f); };
				return 0xFF000000u | part(color.blue) << 16 | part(color.green) << 8 | part(color.red);
			};
			material.color = pack({ water->deepWaterColor.red, water->deepWaterColor.green, water->deepWaterColor.blue });
			material.shallow = pack(water->shallowWaterColor);
			material.key = Mix(1ull << 13 | static_cast<std::uint64_t>(material.color) << 32, material.shallow);
			return material;
		}
		auto* base = static_cast<RE::BSLightingShaderMaterialBase*>(property->material);
		// The game's shader always uses the vertex colours of animated trees
		material.vertexColors = property->flags.any(Flag::kVertexColors, Flag::kTreeAnim);
		// Trees store their wind weight in vertex alpha
		material.vertexAlpha = property->flags.any(Flag::kVertexAlpha) && property->flags.none(Flag::kTreeAnim);
		if (const auto* alpha = a_geometry.GetGeometryRuntimeData().alphaProperty.get(); alpha && alpha->GetAlphaTesting()) {
			material.alphaTested = true;
			material.alphaThreshold = alpha->alphaThreshold;
		}
		const auto add = [&](const RE::NiPointer<RE::NiSourceTexture>& a_texture, const RE::NiPointer<RE::NiSourceTexture>& a_normals) {
			if (material.textureCount == Material::kLayers)
				return;
			material.textures[Material::kLayers + material.textureCount] = a_normals;
			material.textures[material.textureCount++] = a_texture;
		};
		const auto feature = base->GetFeature();
		material.physical = IsPBRShaderProperty(property);
		if (feature == Feature::kMultiTexLand || feature == Feature::kMultiTexLandLODBlend) {
			material.landscape = true;
			material.vertexColors = !globals::features::lodBlending.settings.DisableTerrainVertexColors;
			static const REL::Relocation<std::uintptr_t> vanilla{ RE::BSLightingShaderMaterialLandscape::VTABLE[0] };
			if (*reinterpret_cast<const std::uintptr_t*>(base) == vanilla.address()) {
				const auto* land = static_cast<RE::BSLightingShaderMaterialLandscape*>(base);
				add(base->diffuseTexture, base->normalTexture);
				// numLandscapeTextures does not include the first layer
				const auto layers = std::min<std::size_t>(land->numLandscapeTextures, std::size(land->landscapeDiffuseTexture));
				for (std::size_t i = 0; i < layers; ++i)
					add(land->landscapeDiffuseTexture[i], land->landscapeNormalTexture[i]);
			} else if (const auto* physical = dynamic_cast<BSLightingShaderMaterialPBRLandscape*>(base)) {
				for (std::size_t i = 0; i < std::min<std::size_t>(physical->numLandscapeTextures, physical->landscapeBaseColorTextures.size()); ++i) {
					// Ordinary layers can lie between those of True PBR
					material.linearTextures |= static_cast<std::uint32_t>(physical->isPbr[i]) << material.textureCount;
					add(physical->landscapeBaseColorTextures[i], physical->landscapeNormalTextures[i]);
				}
			}
		} else {
			add(base->diffuseTexture, base->normalTexture);
			material.modelNormals = property->flags.any(Flag::kModelSpaceNormals);
			if (feature == Feature::kGlowMap) {
				static const REL::Relocation<std::uintptr_t> vanilla{ RE::BSLightingShaderMaterialGlowmap::VTABLE[0] };
				if (*reinterpret_cast<const std::uintptr_t*>(base) == vanilla.address()) {
					add(static_cast<RE::BSLightingShaderMaterialGlowmap*>(base)->glowTexture, nullptr);
					material.glowMap = true;
				}
			} else if (material.physical) {
				material.linearTextures = 1;
				// Materials without an emissive map have a black one
				const auto* physical = static_cast<BSLightingShaderMaterialPBR*>(base);
				if (physical->emissiveTexture && physical->emissiveTexture != globals::game::graphicsState->GetRuntimeData().defaultTextureBlack) {
					add(physical->emissiveTexture, nullptr);
					material.glowMap = true;
				}
			}
		}
		constexpr std::uint32_t kHair = 1, kSkin = 2, kFace = 3;  // Mirrors BakeCS.hlsl
		const auto tint = [&](const RE::NiColor& a_color, std::uint32_t a_kind) {
			const auto part = [](float a_value) { return static_cast<std::uint32_t>(std::clamp(a_value, 0.0f, 1.0f) * 255.0f + 0.5f); };
			material.tint = a_kind << 24 | part(a_color.blue) << 16 | part(a_color.green) << 8 | part(a_color.red);
		};
		if (feature == Feature::kHairTint)
			tint(static_cast<const RE::BSLightingShaderMaterialHairTint*>(base)->tintColor, kHair);
		else if (feature == Feature::kFaceGenRGBTint)
			tint(static_cast<const RE::BSLightingShaderMaterialFacegenTint*>(base)->tintColor, kSkin);
		// It is only known once the face or body has been drawn
		if (feature == Feature::kFaceGen || feature == Feature::kFaceGenRGBTint)
			material.colorScale = globals::features::skin.GetBaseColorMultiplier(&a_geometry).value_or(a_known ? a_known->colorScale : 1.0f);
		static const REL::Relocation<std::uintptr_t> face{ RE::BSLightingShaderMaterialFacegen::VTABLE[0] };
		if (feature == Feature::kFaceGen && *reinterpret_cast<const std::uintptr_t*>(base) == face.address()) {
			const auto* facegen = static_cast<const RE::BSLightingShaderMaterialFacegen*>(base);
			add(facegen->tintTexture, nullptr);
			add(facegen->detailTexture, nullptr);
			material.tint = kFace << 24;
		}
		material.key = static_cast<std::uint64_t>(material.tint) << 32 | static_cast<std::uint64_t>(material.vertexColors) | static_cast<std::uint64_t>(material.vertexAlpha) << 1 |
		               static_cast<std::uint64_t>(material.alphaTested) << 2 | static_cast<std::uint64_t>(material.alphaThreshold) << 3 |
		               static_cast<std::uint64_t>(material.landscape) << 11 | static_cast<std::uint64_t>(material.glowMap) << 12 | static_cast<std::uint64_t>(material.modelNormals) << 13 | static_cast<std::uint64_t>(material.linearTextures) << 14 | static_cast<std::uint64_t>(material.physical) << 20;
		material.key = Mix(material.key, std::bit_cast<std::uint32_t>(material.colorScale));
		for (const auto& texture : material.textures)
			material.key = Mix(material.key, reinterpret_cast<std::uintptr_t>(texture.get()));
		material.uvTransform = TransformOf(*property);
		return material;
	}

	void SceneTracker::Steady(Material& a_material, const RE::BSGeometry& a_geometry, TextureMotion& a_motion)
	{
		// Controllers can animate the coordinates, or just the glow. The baked colours follow only what stays the same from visit to visit
		if (a_geometry.GetGeometryRuntimeData().shaderProperty->controllers) {
			const auto now = a_material.uvTransform, before = a_motion.seen.value_or(now);
			a_motion.scales = a_motion.scales || now.x != before.x || now.y != before.y;
			a_motion.shifts = a_motion.shifts || now.z != before.z || now.w != before.w;
			if (a_motion.scales)
				a_material.uvTransform.x = a_material.uvTransform.y = 1.0f;
			if (a_motion.shifts || !a_motion.seen)
				a_material.uvTransform.z = a_material.uvTransform.w = 0.0f;
			a_motion.seen = now;
		}
		a_material.key = MixTransform(a_material.key, a_material.uvTransform);
	}

	float3 SceneTracker::ReadGlow(RE::BSGeometry& a_geometry)
	{
		const auto* shader = a_geometry.GetGeometryRuntimeData().shaderProperty.get();
		if (!shader || !shader->material)
			return {};
		const auto valid = [](const float3& a_glow) { return std::isfinite(a_glow.x + a_glow.y + a_glow.z) ? float3::Max(a_glow, float3{}) : float3{}; };
		if (shader->GetRTTI() == globals::rtti::BSEffectShaderPropertyRTTI.get())
			return valid(EffectColor(a_geometry));
		if (shader->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get())
			return {};
		const auto* property = static_cast<const RE::BSLightingShaderProperty*>(shader);
		if (!property->emissiveColor)
			return {};
		const auto& linearLighting = globals::features::linearLighting;
		const auto color = linearLighting.SRGBToWorking(*property->emissiveColor);
		const float scale = property->emissiveMult * (linearLighting.IsLinearLightingActive() ? linearLighting.settings.emitColorMult : 1.0f) * globals::features::interiorSun.GetWindowGlow(a_geometry);
		return valid({ color.red * scale, color.green * scale, color.blue * scale });
	}

	std::uint32_t SceneTracker::PlaceGlow(Instance& a_instance, std::uint32_t a_flags)
	{
		if (a_flags & kInstanceWater)
			return a_flags;
		const auto* property = a_instance.geometry->GetGeometryRuntimeData().shaderProperty.get();
		// True PBR only glows where a map says so
		const bool physical = a_instance.material.physical, effect = a_instance.material.effect, dark = !effect && physical && !a_instance.material.glowMap;
		if (dark && a_instance.glow) {
			// First, as it keeps the slot until the next still tree has arrived
			stillDirty = stillDirty || a_instance.Still();
			placeDue = placeDue || a_instance.moving;
			glowing[a_instance.glow] = nullptr;
			Release({ .glow = std::exchange(a_instance.glow, 0u) });
		}
		if (!a_instance.glow) {
			// External emittance may be black now and lit later, so it always gets a slot
			const bool outside = property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kExternalEmittance);
			if (dark || (!effect && !outside && ReadGlow(*a_instance.geometry) == float3{}))
				return a_flags;
			constexpr std::size_t kMostGlows = 1u << (32 - kGlowPlaceShift);
			if (!freeGlows.empty()) {
				a_instance.glow = freeGlows.back();
				freeGlows.pop_back();
			} else if (glowing.size() < kMostGlows) {
				a_instance.glow = static_cast<std::uint32_t>(glowing.size());
				glowing.push_back(nullptr);
			} else {
				// Slot 0 is black
				return effect ? a_flags | kInstanceEffect : a_flags;
			}
			glowing[a_instance.glow] = a_instance.geometry.get();
		}
		if (effect)
			return a_flags | kInstanceEffect | a_instance.glow << kGlowPlaceShift;
		// The place in the glow colours takes the bits of the colour, which is then that of snow
		if (a_flags & kInstanceSnow)
			a_flags &= property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kSnow) ? (1u << kSnowColorShift) - 1 : ((1u << kSnowSteepShift) - 1) & ~kInstanceSnow;
		return a_flags | kInstanceGlows | (physical ? kInstanceGlowAlone : 0) | a_instance.glow << kGlowPlaceShift;
	}

	// Emissive colours change with weather, time and animation. They are kept outside the BVH, so updates need no rebuild
	void SceneTracker::UpdateGlows()
	{
		bool changed = !glowBuffer || glowColors.size() != glowing.size();
		glowColors.resize(glowing.size());
		for (std::size_t i = 0; i < glowing.size(); ++i) {
			float4 now{};
			if (auto* geometry = glowing[i]) {
				const auto glow = ReadGlow(*geometry);
				const auto& instance = instances[instanceOf.at(geometry)];
				const auto& particles = instance.particles;
				// The fill factor scales linear light, so convert it to scene colour
				const float filled = ToScene(float3(particles.w)).x;
				// Stored in w. Effects: their EffectKind, which selects the brightness. Others: offset of the glow
				// map's samples, or 0
				float more = 0.0f;
				if (instance.material.effect)
					more = static_cast<float>(instance.kind);
				else if (instance.colors)
					more = static_cast<float>(instance.shownIn > stillReceived ? instance.shownGlow : instance.colors->glow);
				now = { glow.x * particles.x * filled, glow.y * particles.y * filled, glow.z * particles.z * filled, more };
			}
			changed = changed || now != glowColors[i];
			glowColors[i] = now;
		}
		if (changed)
			UploadDynamic(glowBuffer, glowCapacity, glowColors, "RTGI::GlowColors");
	}

	void SceneTracker::VisitGeometry(RE::BSGeometry& a_geometry)
	{
		std::uint32_t flags = 0;
		const auto it = instanceOf.find(&a_geometry);
		const bool character = IsCharacter(&a_geometry);
		const bool effect = !character && AddsLight(a_geometry, it != instanceOf.end()), posed = !effect && IsPosed(a_geometry);
		const bool accepted = effect || Accepts(a_geometry, posed, it != instanceOf.end(), flags);
		const bool loose = accepted && !effect && !(flags & kInstanceWater) && (character || IsPhysical(a_geometry));
		if (!accepted || (loose && !followsLoose)) {
			if (it != instanceOf.end())
				Remove(it->second);
			return;
		}
		if (loose && !(flags & kInstanceSnow) && a_geometry.GetGeometryRuntimeData().shaderProperty->flags.none(RE::BSShaderProperty::EShaderPropertyFlag::kTwoSided))
			flags |= kInstanceOneSided;
		const auto kind = effect ? static_cast<std::uint8_t>(KindOf(a_geometry)) : std::uint8_t{};
		const auto room = RoomOf(a_geometry);
		const auto planes = effect ? PlanesOf(a_geometry) : 0;
		auto* renderer = planes ? PlaneShape(planes) : RendererOf(a_geometry);
		const auto shape = ShapeOf(a_geometry, *renderer, posed);
		auto material = effect ? ReadEffect(a_geometry) : ReadMaterial(a_geometry, it != instanceOf.end() ? &instances[it->second].material : nullptr);
		TextureMotion motion;
		Steady(material, a_geometry, it != instanceOf.end() ? instances[it->second].motion : motion);
		if (it != instanceOf.end()) {
			auto& known = instances[it->second];
			known.walk = walkIndex;
			known.kind = kind;
			if (known.shape == shape && known.posed == posed) {
				if (known.loose != loose) {
					stillDirty = stillDirty || known.Still();
					placeDue = placeDue || known.moving;
					known.loose = loose;
					known.drifts = false;
					known.world = WorldOf(a_geometry, known.skeleton.get());
					known.moving = posed && !loose;
					known.restsIn = 0;
					if (!loose && !posed)
						Settle(known);
				}
				if (known.material.key != material.key) {
					// The old colours stay in use until the new ones are baked
					if (known.colors) {
						if (known.nextColors)
							ReleaseColors(*known.nextColors);
						known.nextColors = UseColors(*known.mesh, material, flags & kInstanceWater);
					}
					for (const auto& texture : known.material.textures)
						Retire(texture);
					material.shape = known.material.shape;
					known.material = std::move(material);
				} else if (material.paletteColor || material.paletteAlpha) {
					// Flames change their palette all the time. Following their mean needs few bakes, and the light stays calm
					constexpr float kFollow = 0.1f, kLeastChange = 0.05f;
					known.palette = float2::Lerp(known.palette, { material.paletteRow, material.paletteAlphaRow }, kFollow);
					const auto& [color, alpha] = std::tie(known.palette.x, known.palette.y);
					if (std::max(std::abs(color - known.material.paletteRow), std::abs(alpha - known.material.paletteAlphaRow)) > kLeastChange) {
						known.material.paletteRow = color;
						known.material.paletteAlphaRow = alpha;
						// The old colours stay in use until the new ones replace them
						if (known.colors)
							known.colors->baked = known.colors->partial = false;
					}
				}
				flags = PlaceGlow(known, flags);
				if (known.flags != flags || known.room != room) {
					known.flags = flags;
					known.room = room;
					stillDirty = stillDirty || known.Still();
				}
				return;
			}
			Remove(it->second);
		}

		Instance instance;
		instance.geometry.reset(&a_geometry);
		instance.renderer = renderer;
		instance.shape = shape;
		instance.posed = posed;
		instance.kind = kind;
		instance.room = room;
		instance.palette = { material.paletteRow, material.paletteAlphaRow };
		instance.material = std::move(material);
		instance.motion = motion;
		instance.skeleton.reset(SkeletonOf(a_geometry));
		if (const auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get())
			instance.partition = skin->skinPartition;
		instance.planes = planes;
		if (!planes)
			instance.world = WorldOf(a_geometry, instance.skeleton.get());
		else if (IsParticles(a_geometry)) {
			instance.particles.w = 0.0f;
			ReadParticles(instance);
		} else {
			instance.material.shape = ReadShape(a_geometry);
			ReadBillboard(instance);
		}
		instance.flags = PlaceGlow(instance, flags);
		instance.walk = walkIndex;
		instance.loose = loose;
		instance.moving = posed && !loose;
		instance.movingUntil = frame + kMovingFrames;
		++shapeUses[shape];
		instanceOf[&a_geometry] = instances.size();
		waiting.push_back(instances.size());
		instances.push_back(std::move(instance));
	}

	void SceneTracker::ReleaseCopy(Instance& a_instance)
	{
		a_instance.dueIn = 0;
		if (!std::exchange(a_instance.copied, false))
			return;
		nodePool->Free(a_instance.pose.firstNode, a_instance.mesh->nodeCount);
		trianglePool->Free(a_instance.pose.firstTriangle, a_instance.mesh->triangleCount);
	}

	// Keeps samples and glow slots until the still tree on the GPU no longer refers to them
	void SceneTracker::Release(Released a_released)
	{
		a_released.until = stillRequests + (stillDirty ? 1 : 0);
		if (!Free(a_released))
			released.push_back(a_released);
	}

	bool SceneTracker::Free(const Released& a_released)
	{
		if (a_released.until > stillReceived)
			return false;
		if (a_released.sampleCount)
			samplePool->Free(a_released.firstSample, a_released.sampleCount);
		if (a_released.glow)
			freeGlows.push_back(a_released.glow);
		return true;
	}

	void SceneTracker::FreeReleased()
	{
		std::erase_if(released, [&](const Released& a_released) { return Free(a_released); });
	}

	void SceneTracker::ReleaseColors(Colors& a_colors)
	{
		if (--a_colors.users)
			return;
		Release({ .firstSample = a_colors.first, .sampleCount = a_colors.count });
		for (auto& texture : a_colors.textures)
			Retire(std::move(texture));
		const auto key = a_colors.key;  // Erasing destroys a_colors
		colors.erase(key);
	}

	void SceneTracker::ReleaseData(Instance& a_instance)
	{
		placeDue = placeDue || a_instance.moving;
		ReleaseCopy(a_instance);
		for (auto** used : { &a_instance.colors, &a_instance.nextColors }) {
			if (auto* entry = std::exchange(*used, nullptr))
				ReleaseColors(*entry);
		}
		if (a_instance.mesh && --a_instance.mesh->users == 0) {
			a_instance.mesh->unusedSince = frame;
			a_instance.mesh->until = stillRequests + (stillDirty ? 1 : 0);
		}
		a_instance.mesh = nullptr;
	}

	void SceneTracker::Remove(std::size_t a_index)
	{
		auto& instance = instances[a_index];
		stillDirty = stillDirty || (instance.colors && instance.Still());
		ReleaseData(instance);
		if (instance.glow) {
			glowing[instance.glow] = nullptr;
			Release({ .glow = instance.glow });
		}
		Retire(instance);
		// Without users the game may free the mesh and reuse its address
		if (const auto uses = shapeUses.find(instance.shape); uses != shapeUses.end() && --uses->second == 0) {
			shapeUses.erase(uses);
			meshOf.erase(instance.shape);
		}
		instanceOf.erase(instance.geometry.get());
		if (const auto end = instances.size() - 1; a_index != end) {
			instances[a_index] = std::move(instances[end]);
			instanceOf[instances[a_index].geometry.get()] = a_index;
		}
		instances.pop_back();
		waitingDirty = true;
	}

	// Called when an object has moved: transfers it from the still tree to the moving tree
	void SceneTracker::Move(Instance& a_instance)
	{
		a_instance.movingUntil = frame + kMovingFrames;
		stillDirty = stillDirty || (a_instance.colors && a_instance.Still());
		a_instance.restsIn = 0;
		// Butterflies and fish count as loose. Other small objects only move once, to their place
		constexpr std::uint32_t kDriftingMoves = 4;
		constexpr float kSmall = 32.0f;
		if (++a_instance.moves > kDriftingMoves && !a_instance.planes && a_instance.geometry->worldBound.radius < kSmall) {
			placeDue = placeDue || a_instance.moving;
			a_instance.drifts = true;
			a_instance.moving = false;
			return;
		}
		// If the moving tree is full, the object stays in the still tree, which is rebuilt and follows it with a delay
		if (!a_instance.moving && movers < kMostMoving) {
			a_instance.moving = true;
			++movers;
		}
	}

	// Called when a loose object has become scenery at rest. It is in the moving tree until the still one contains it
	void SceneTracker::Settle(Instance& a_instance)
	{
		a_instance.moves = 0;
		a_instance.moving = movers < kMostMoving;
		a_instance.restsIn = a_instance.moving ? stillRequests + 1 : 0;
		movers += a_instance.moving;
		placeDue = placeDue || a_instance.moving;
		stillDirty = true;
	}

	void SceneTracker::UpdateTransforms()
	{
		const auto read = [&](Instance& a_instance) {
			if (a_instance.planes) {
				if (IsParticles(*a_instance.geometry))
					ReadParticles(a_instance);
				else
					ReadBillboard(a_instance);
				return;
			}
			const auto world = WorldOf(*a_instance.geometry, a_instance.skeleton.get());
			if (std::memcmp(&world, &a_instance.world, sizeof(world)) == 0)
				return;
			a_instance.world = world;
			Move(a_instance);
		};
		for (auto& instance : instances) {
			if (instance.posed || instance.Loose())
				continue;
			if (instance.movingUntil > frame) {
				read(instance);
			} else if (instance.moving && !instance.restsIn) {
				// It stays in the moving tree until the still one contains it
				instance.restsIn = stillRequests + 1;
				instance.moves = 0;
				stillDirty = true;
			}
		}
		const auto count = instances.size();
		for (std::size_t i = 0; i < (count + kTransformShare - 1) / kTransformShare; ++i) {
			auto& instance = instances[transformCursor++ % count];
			// Hidden objects stay known, so that they are back at once
			if (const bool hidden = !IsShown(*instance.geometry); hidden != instance.hidden) {
				instance.hidden = hidden;
				stillDirty = stillDirty || (instance.colors && instance.Rests());
			}
			if (instance.drifts) {
				// It returns to the scene once it has stopped for good, as the parts of a trap do
				const auto world = WorldOf(*instance.geometry, instance.skeleton.get());
				if (std::memcmp(&world, &instance.world, sizeof(world)) != 0) {
					instance.world = world;
					instance.movingUntil = frame + kMovingFrames;
				} else if (instance.movingUntil <= frame) {
					instance.drifts = false;
					Settle(instance);
				}
			} else if (instance.movingUntil <= frame && !instance.posed && !instance.loose) {
				read(instance);
			}
		}
	}

	// Fits the crossed planes to an effect. They only move when it has clearly left them, as every move changes the trees
	void SceneTracker::FitPlanes(Instance& a_instance, const RE::NiPoint3& a_center, float a_size)
	{
		constexpr float kLeft = 0.35f, kShrunk = 0.6f, kGrown = 1.5f;
		auto& world = a_instance.world;
		if (world.translate.GetDistance(a_center) > kLeft * world.scale || a_size < kShrunk * world.scale || a_size > kGrown * world.scale) {
			world.translate = a_center;
			world.scale = a_size;
			Move(a_instance);
		}
	}

	// Fits the planes to a particle system and averages the light of its particles
	void SceneTracker::ReadParticles(Instance& a_instance)
	{
		const auto* system = static_cast<const RE::NiParticleSystem*>(a_instance.geometry.get());
		const auto* data = system->GetParticlesRuntimeData().particleData.get();
		if (!data)
			return;
		const auto& arrays = data->GetParticlesRuntimeData();
		const std::uint32_t count = arrays.positions && arrays.radii && arrays.sizes ? std::min(arrays.numVertices, data->maxNumVertices) : 0;
		const bool local = !system->GetParticleSystemRuntimeData().isWorldspace;
		const auto& linearLighting = globals::features::linearLighting;

		constexpr float kFollow = 0.25f;  // Share of a new value per frame
		const auto& runtime = system->GetGeometryRuntimeData();
		const float power = runtime.shaderProperty && CurvesOpacity(*runtime.shaderProperty, runtime.alphaProperty.get()) ? kGameGamma : 1.0f;
		float area = 0.0f, size = 0.0f, squares = 0.0f;
		float3 center, color;
		const auto each = [&](auto&& a_visit) {
			for (std::uint32_t i = 0; i < count; ++i) {
				// World space particles are still stored divided by the system's scale
				const float scale = a_instance.geometry->world.scale;
				const float half = arrays.radii[i] * arrays.sizes[i] * scale;
				const auto place = local ? a_instance.geometry->world * arrays.positions[i] : arrays.positions[i] * scale;
				const float share = half * half;
				if (share > 0.0f && std::isfinite(share + place.x + place.y + place.z))
					a_visit(i, half, share, float3(place.x, place.y, place.z));
			}
		};
		each([&](std::uint32_t a_particle, float a_half, float a_share, const float3& a_place) {
			area += a_share;
			size += a_share * a_half;
			center += a_place * a_share;
			const auto tint = arrays.color ? arrays.color[a_particle] : RE::NiColorA(1.0f, 1.0f, 1.0f, 1.0f);
			const auto working = linearLighting.SRGBToWorking(RE::NiColor{ tint.red, tint.green, tint.blue });
			color += ToLinear(float3(working.red, working.green, working.blue) * std::pow(std::max(tint.alpha, 0.0f), power)) * a_share;
		});
		if (area <= 0.0f) {
			// No particles at the moment: the planes stay, and their light fades out
			a_instance.particles.w *= 1.0f - kFollow;
			if (a_instance.world.scale == 1.0f)
				a_instance.world.translate = a_instance.geometry->worldBound.center;
			return;
		}
		center /= area;
		color = ToScene(color / area);
		each([&](std::uint32_t, float, float a_share, const float3& a_place) { squares += a_share * float3::DistanceSquared(a_place, center); });
		const float radius = std::min(size / area + std::sqrt(squares / area), kLargestPlane);

		FitPlanes(a_instance, { center.x, center.y, center.z }, radius);
		const auto& world = a_instance.world;
		// Scales the light so that the planes emit as much in total as the camera facing particles
		float filled = kQuadArea * area / (PlanesSeen(a_instance.planes) * world.scale * world.scale);
		// Alpha blended particles cover each other, so their light is limited
		if (const auto* alpha = runtime.alphaProperty.get(); alpha && alpha->GetDestBlendMode() == RE::NiAlphaProperty::AlphaFunction::kInvSrcAlpha)
			filled = std::min(filled, 1.0f);
		const float4 now(color.x, color.y, color.z, PlanePeak() * filled);
		if (!(a_instance.particles.w > 0.0f))
			a_instance.particles = { now.x, now.y, now.z, 0.0f };
		a_instance.particles = float4::Lerp(a_instance.particles, now, kFollow);
	}

	void SceneTracker::ReadBillboard(Instance& a_instance)
	{
		const auto& bound = a_instance.geometry->worldBound;
		const float whole = bound.radius * std::numbers::sqrt2_v<float> * 0.5f, half = std::min(whole, kLargestPlane);
		FitPlanes(a_instance, bound.center, half);
		const auto& world = a_instance.world;
		// Scales the light so that the planes emit as much in total as the mesh, including its overlapping layers
		constexpr float kMostLayers = 4.0f;
		const float scale = a_instance.geometry->world.scale;
		const float area = a_instance.material.shape ? a_instance.material.shape->area * scale * scale / (world.scale * world.scale) : kQuadArea * whole * whole / (half * half);
		a_instance.particles.w = PlanePeak() * std::min(area, kMostLayers * kQuadArea * whole * whole / (half * half)) / PlanesSeen(a_instance.planes);
	}

	void SceneTracker::RequestMesh(Instance& a_instance)
	{
		meshOf[a_instance.shape] = 0;
		MeshSource source;
		std::memcpy(&source.descriptor, &a_instance.renderer->vertexDesc, sizeof(source.descriptor));
		source.vertices = a_instance.renderer->rawVertexData;
		source.indices = a_instance.renderer->rawIndexData;
		// The result references what owns the data, which keeps it alive during the job and releases it on this thread. A mod
		// may replace the skin partition of a geometry at any time
		auto result = std::make_shared<MeshResult>();
		result->shape = a_instance.shape;
		result->geometry = a_instance.geometry;
		result->generation = generation;

		if (auto* skin = a_instance.geometry->GetGeometryRuntimeData().skinInstance.get(); skin && a_instance.partition) {
			// Triangles are split into partitions with few bones each, which share one vertex buffer
			const auto& partition = *a_instance.partition;
			result->partition = a_instance.partition;
			auto triangles = std::make_shared<std::vector<std::uint8_t>>();
			std::size_t positionBytes = 0;
			if (auto* dynamic = a_instance.geometry->AsDynamicTriShape()) {
				// The game may update the morphed positions at the same time, so copy them under its lock
				auto& kept = dynamic->GetDynamicTrishapeRuntimeData();
				RE::BSSpinLockGuard guard(kept.lock);
				positionBytes = partition.vertexCount * sizeof(float4);
				if (!kept.dynamicData || kept.dataSize < positionBytes)
					return;
				const auto* first = static_cast<const std::uint8_t*>(kept.dynamicData);
				triangles->assign(first, first + positionBytes);
			}
			const auto shown = ShownParts(*skin, partition.numPartitions);
			for (std::uint32_t i = 0; i < partition.numPartitions; ++i) {
				const auto& group = partition.partitions[i];
				if (i < 32 && !(shown >> i & 1))
					continue;
				if (!group.buffData || !group.buffData->rawIndexData)
					continue;
				const auto* first = reinterpret_cast<const std::uint8_t*>(group.buffData->rawIndexData);
				triangles->insert(triangles->end(), first, first + static_cast<std::size_t>(group.triangles) * 3 * sizeof(std::uint16_t));
				source.triangleCount += group.triangles;
			}
			source.vertexCount = partition.vertexCount;
			source.indices = reinterpret_cast<const std::uint16_t*>(triangles->data() + positionBytes);
			source.positions = positionBytes ? reinterpret_cast<const float4*>(triangles->data()) : nullptr;
			source.skinned = a_instance.posed;
			if (source.vertices && source.triangleCount)
				PushBuild(source, std::move(result), std::move(triangles));
			return;
		}

		if (a_instance.planes) {
			source.vertexCount = a_instance.planes * kPlaneVertices;
			source.triangleCount = a_instance.planes * kPlaneTriangles;
		} else {
			const auto& shape = static_cast<RE::BSTriShape*>(a_instance.geometry.get())->GetTrishapeRuntimeData();
			source.vertexCount = shape.vertexCount;
			source.triangleCount = shape.triangleCount;
		}
		auto storage = source.vertices && source.indices ? nullptr : ReadLand(*a_instance.geometry, source);
		if (source.vertices && source.indices)
			PushBuild(source, std::move(result), std::move(storage));
	}

	void SceneTracker::PushBuild(const MeshSource& a_source, std::shared_ptr<MeshResult> a_result, std::shared_ptr<std::vector<std::uint8_t>> a_storage)
	{
		++pendingMeshes;
		workers->Push([this, a_source, a_result, a_storage] {
			if (a_result->generation == generation) {
				a_result->hash = a_source.ContentHash() | 1;
				{
					std::lock_guard lock(resultMutex);
					a_result->loaded = loadedMeshes.contains(a_result->hash);
				}
				if (!a_result->loaded) {
					try {
						a_result->data = BuildMesh(a_source);
					} catch (const std::exception& error) {
						logger::error("[RTGI] Cannot build a mesh of {} vertices and {} triangles: {}", a_source.vertexCount, a_source.triangleCount, error.what());
					}
				}
			}
			std::lock_guard lock(resultMutex);
			meshResults.push_back(std::move(*a_result));
		});
	}

	void SceneTracker::ReceiveMeshes()
	{
		std::size_t uploaded = 0;
		while (uploaded < kUploadBytesPerFrame) {
			MeshResult result;
			{
				std::lock_guard lock(resultMutex);
				if (meshResults.empty())
					return;
				result = std::move(meshResults.front());
				meshResults.pop_front();
			}
			Retire(result.geometry);
			Retire(result.partition);
			if (result.generation != generation)
				continue;
			--pendingMeshes;
			if (!result.data && !result.loaded)
				continue;
			if (result.data && !meshes.contains(result.hash)) {
				const auto& data = *result.data;
				const auto count = [](const auto& a_elements) { return static_cast<std::uint32_t>(a_elements.size()); };
				MakeRoom(count(data.nodes), count(data.triangles), count(data.vertices), count(data.skin));
				auto mesh = std::make_unique<Mesh>();
				mesh->hash = result.hash;
				mesh->nodeCount = static_cast<std::uint32_t>(data.nodes.size());
				mesh->triangleCount = static_cast<std::uint32_t>(data.triangles.size());
				mesh->vertexCount = static_cast<std::uint32_t>(data.vertices.size());
				mesh->firstNode = nodePool->Allocate(mesh->nodeCount);
				mesh->firstTriangle = trianglePool->Allocate(mesh->triangleCount);
				mesh->firstVertex = vertexPool->Allocate(mesh->vertexCount);
				mesh->bounds = data.bounds;
				if (!data.skin.empty()) {
					mesh->bones = data.bones;
					mesh->levels = data.levels;
					mesh->firstSkin = skinPool->Allocate(mesh->vertexCount);
					skinPool->Upload(mesh->firstSkin, data.skin.data(), mesh->vertexCount);
				}
				mesh->uvDensity = data.uvDensity;
				mesh->unusedSince = frame;
				nodePool->Upload(mesh->firstNode, data.nodes.data(), mesh->nodeCount);
				trianglePool->Upload(mesh->firstTriangle, data.triangles.data(), mesh->triangleCount);
				vertexPool->Upload(mesh->firstVertex, data.vertices.data(), mesh->vertexCount);
				uploaded += data.nodes.size() * sizeof(BvhNode) + data.triangles.size() * sizeof(BvhTriangle) + data.vertices.size() * sizeof(BakeVertex);
				meshes[result.hash] = std::move(mesh);
				std::lock_guard lock(resultMutex);
				loadedMeshes.insert(result.hash);
			}
			if (shapeUses.contains(result.shape))
				meshOf[result.shape] = result.hash;
		}
	}

	void SceneTracker::AssignData()
	{
		if (waitingDirty) {
			waitingDirty = false;
			waiting.clear();
			for (std::size_t i = 0; i < instances.size(); ++i) {
				if (!instances[i].colors)
					waiting.push_back(i);
			}
		}
		std::erase_if(waiting, [&](std::size_t a_index) {
			auto& instance = instances[a_index];
			if (instance.colors)
				return true;
			const auto known = meshOf.find(instance.shape);
			if (known == meshOf.end()) {
				RequestMesh(instance);
				return false;
			}
			if (!known->second)
				return false;
			const auto found = meshes.find(known->second);
			if (found == meshes.end()) {
				meshOf.erase(known);
				return false;
			}
			instance.mesh = found->second.get();
			++instance.mesh->users;
			instance.colors = UseColors(*instance.mesh, instance.material, instance.flags & kInstanceWater);
			stillDirty = stillDirty || instance.Still();
			return true;
		});
	}

	SceneTracker::Colors* SceneTracker::UseColors(const Mesh& a_mesh, const Material& a_material, bool a_water)
	{
		const std::pair key{ a_mesh.hash, a_material.key };
		auto& entry = colors[key];
		if (!entry) {
			entry = std::make_unique<Colors>();
			entry->key = key;
			entry->textures = a_material.textures;
			const auto triangles = a_mesh.triangleCount;
			entry->glow = a_material.glowMap ? 2 * triangles : 0;
			entry->count = (a_material.glowMap ? 3 : 2) * triangles;
			std::vector<BakedCorners> unbaked(entry->count);
			for (std::uint32_t i = 0; i < triangles; ++i) {
				unbaked[2 * i].fill(a_material.color);
				unbaked[2 * i + 1].fill(0xFF0000u);  // The triangle's own normal (no tilt), and a snow mask of 1
			}
			if (a_water)
				unbaked[0][1] = a_material.shallow;
			entry->first = samplePool->Allocate(entry->count);
			samplePool->Upload(entry->first, unbaked.data(), entry->count);
		}
		++entry->users;
		return entry.get();
	}

	void SceneTracker::Bake(const BakeShaders& a_shaders, ID3D11SamplerState* a_sampler)
	{
		if (!a_shaders.objects || !a_shaders.landscape) {
			// Keeps the scene from counting as complete while its colours are placeholders
			statistics.pendingBakes = 1;
			return;
		}
		auto* context = globals::d3d::context;
		std::uint32_t baked = 0, triangles = 0, pending = 0;
		const std::uint32_t most = settled ? 1 : kLoadingBakes;
		for (auto& instance : instances) {
			if (instance.nextColors && (instance.nextColors->baked || instance.nextColors->partial || !instance.material.textureCount)) {
				// First, as it keeps the old colours until the next still tree has arrived
				stillDirty = stillDirty || instance.Still();
				placeDue = placeDue || instance.moving;
				if (!instance.moving && !instance.Loose()) {
					instance.shownGlow = instance.shownIn > stillReceived ? instance.shownGlow : instance.colors->glow;
					instance.shownIn = stillRequests + 1;
				}
				ReleaseColors(*instance.colors);
				instance.colors = std::exchange(instance.nextColors, nullptr);
			}
			auto* target = instance.nextColors ? instance.nextColors : instance.colors;
			if (!target || target->baked || !instance.material.textureCount)
				continue;
			// Textures may still be streaming in
			std::array<ID3D11ShaderResourceView*, 2 * Material::kLayers> textures{};
			bool ready = true;
			for (std::size_t i = 0; i < textures.size(); ++i) {
				const auto* texture = instance.material.textures[i].get();
				if (texture && texture->rendererTexture)
					textures[i] = REX::W32::AsReal(texture->rendererTexture->resourceView);
				ready = ready && (textures[i] || !texture);
			}
			if (!ready) {
				// A texture that never loads must neither keep the scene from settling nor the others from being used. The
				// layers of the landscape are blended, so it needs all of them
				auto& entry = *target;
				if (entry.missedSince == Clock::time_point{})
					entry.missedSince = Clock::now();
				const bool patient = MillisecondsSince(entry.missedSince) < kTexturePatienceMs;
				if (patient && !instance.loose)
					++pending;
				if (patient || entry.partial || instance.material.landscape || !textures[0])
					continue;
			}
			const std::uint32_t cost = instance.mesh->triangleCount * (target->glow ? kGlowCost : 1);
			if (baked && (baked >= most * kBakesPerFrame || triangles + cost > most * kBakedTrianglesPerFrame)) {
				++pending;
				continue;
			}
			if (!baked) {
				ID3D11UnorderedAccessView* output = samplePool->UAV();
				ID3D11ShaderResourceView* vertices = vertexPool->SRV();
				ID3D11ShaderResourceView* indices = trianglePool->SRV();
				ID3D11Buffer* constants = bakeConstants->CB();
				context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
				context->CSSetShaderResources(0, 1, &vertices);
				context->CSSetShaderResources(3, 1, &indices);
				context->CSSetConstantBuffers(0, 1, &constants);
				context->CSSetSamplers(0, 1, &a_sampler);
			}
			const auto& mesh = *instance.mesh;
			const auto& material = instance.material;
			const auto& entry = *target;
			context->CSSetShader(material.landscape ? a_shaders.landscape : a_shaders.objects, nullptr, 0);
			// Planes without a readable mesh show the mean of the whole texture
			static const BillboardShape kWholeTexture{ 0.0f, { float4(0.5f, 0.5f, 1.0f, 0.0f) }, { float4(1.0f, 1.0f, 1.0f, 1.0f) } };
			auto shape = material.shape ? *material.shape : kWholeTexture;
			// The coordinates of planes are places on them instead of in a texture
			const auto uv = instance.planes ? float4{ 1.0f, 1.0f, 0.0f, 0.0f } : material.uvTransform;
			const auto lengthen = [](const float4& a_transform) { return std::sqrt(std::abs(a_transform.x * a_transform.y)); };
			if (material.shape) {
				for (auto& at : shape.places)
					at = { at.x * material.uvTransform.x + material.uvTransform.z, at.y * material.uvTransform.y + material.uvTransform.w, at.z * lengthen(material.uvTransform), 0.0f };
			}
			const std::uint32_t points = !instance.planes ? 0 : material.shape ? BillboardShape::kPoints :
			                                                                     1;
			bakeConstants->Update(BakeConstants{ mesh.firstVertex, mesh.firstTriangle, mesh.triangleCount, entry.first, entry.glow ? entry.first + entry.glow : 0, material.textureCount,
				material.vertexColors, material.vertexAlpha, mesh.uvDensity * lengthen(uv), material.alphaTested, material.alphaThreshold / 255.0f, material.modelNormals,
				material.effect, material.textureAlpha, material.paletteColor, material.paletteAlpha, material.paletteRow, material.paletteAlphaRow, material.linearTextures, points, material.physical, material.tint, material.colorScale, material.curvedAlpha, uv,
				shape.places, shape.tints });
			context->CSSetShaderResources(kBakeTextures, static_cast<UINT>(textures.size()), textures.data());
			constexpr std::uint32_t kGroupSize = 64;
			context->Dispatch((mesh.triangleCount + kGroupSize - 1) / kGroupSize, 1, 1);
			target->baked = ready;
			target->partial = !ready;
			++baked;
			triangles += cost;
		}
		statistics.pendingBakes = pending;
		if (baked) {
			ID3D11UnorderedAccessView* output = nullptr;
			std::array<ID3D11ShaderResourceView*, kBakeTextures + 2 * Material::kLayers> views{};
			ID3D11Buffer* constants = nullptr;
			context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
			context->CSSetShaderResources(0, static_cast<UINT>(views.size()), views.data());
			context->CSSetConstantBuffers(0, 1, &constants);
			context->CSSetShader(nullptr, nullptr, 0);
		}
	}

	void SceneTracker::ReceiveStill()
	{
		std::unique_ptr<StillTree> still;
		{
			std::lock_guard lock(resultMutex);
			still = std::move(stillResult);
		}
		if (!still)
			return;
		stillBuilding = false;
		if (still->generation != generation)
			return;
		const auto& [nodes, placed] = still->tree;
		Reserve<BvhNode>(sceneNodes, sceneNodeCapacity, kStillNodes + static_cast<std::uint32_t>(nodes.size()), "RTGI::SceneNodes");
		Reserve<BvhInstance>(sceneInstances, sceneInstanceCapacity, kFirstStill + static_cast<std::uint32_t>(placed.size()), "RTGI::SceneInstances");
		stillRoot = nodes.front();
		sceneNodes->UpdateRange(nodes.data() + 1, kStillNodes * sizeof(BvhNode), (nodes.size() - 1) * sizeof(BvhNode));
		sceneInstances->UpdateRange(placed.data(), kFirstStill * sizeof(BvhInstance), placed.size() * sizeof(BvhInstance));
		placeDue = true;
		for (auto& instance : instances) {
			if (instance.restsIn && instance.restsIn <= still->index) {
				instance.moving = false;
				instance.restsIn = 0;
			}
		}
		stillReceived = still->index;
		FreeReleased();
		statistics.placed = static_cast<std::uint32_t>(placed.size());
		settled = settled || (still->complete && still->index > lastUnbaked);
	}

	SceneTracker::InstanceTree SceneTracker::BuildTree(std::span<const Placement> a_placements, bool a_fast)
	{
		// Leaves room for the other trees in the index range. A tree has fewer nodes than instances
		constexpr std::size_t kMost = BvhNode::kMostPlaces - kFirstStill;
		if (a_placements.size() > kMost) {
			static std::atomic_bool logged = false;
			if (!logged.exchange(true))
				logger::warn("[RTGI] {} objects are more than the scene can hold. Some are missing", a_placements.size());
			a_placements = a_placements.first(kMost);
		}
		std::vector<Bounds> bounds(a_placements.size());
		std::vector<BvhInstance> placed(a_placements.size());
		for (std::size_t i = 0; i < a_placements.size(); ++i) {
			const auto& placement = a_placements[i];
			const auto& rotation = placement.world.rotate.entry;
			const auto& translation = placement.world.translate;
			const float scale = placement.world.scale;
			const float3 center = (placement.bounds.min + placement.bounds.max) * 0.5f;
			const float3 half = (placement.bounds.max - placement.bounds.min) * 0.5f;
			const auto along = [&](int a_row, float a_offset, float& a_min, float& a_max) {
				const auto* r = rotation[a_row];
				const float middle = (r[0] * center.x + r[1] * center.y + r[2] * center.z) * scale + a_offset;
				// Padding for flat boxes, as float precision is low far from the origin
				constexpr float kPad = 0.05f;
				const float reach = (std::abs(r[0]) * half.x + std::abs(r[1]) * half.y + std::abs(r[2]) * half.z) * scale + kPad;
				a_min = middle - reach;
				a_max = middle + reach;
			};
			along(0, translation.x, bounds[i].min.x, bounds[i].max.x);
			along(1, translation.y, bounds[i].min.y, bounds[i].max.y);
			along(2, translation.z, bounds[i].min.z, bounds[i].max.z);
			auto& instance = placed[i];
			for (int row = 0; row < 3; ++row) {
				const float x = rotation[0][row] / scale, y = rotation[1][row] / scale, z = rotation[2][row] / scale;
				instance.worldToObject[row] = { x, y, z, -(x * translation.x + y * translation.y + z * translation.z) };
			}
			instance.firstNode = placement.firstNode | std::uint32_t{ placement.room } << BvhInstance::kRoomShift;
			instance.firstTriangle = placement.firstTriangle;
			instance.firstSample = placement.firstSample;
			instance.flags = placement.flags;
		}
		InstanceTree tree;
		std::vector<std::uint32_t> order;
		tree.nodes = a_fast ? BuildSortedBvh(bounds, order) : BuildInstanceBvh(bounds, order);
		tree.instances.reserve(placed.size());
		for (const auto index : order)
			tree.instances.push_back(placed[index]);
		return tree;
	}

	void SceneTracker::RequestStill()
	{
		const bool complete = AllBuilt();
		if (stillBuilding || (!stillDirty && (settled || !complete)))
			return;
		stillDirty = false;
		stillBuilding = true;

		auto placements = std::make_shared<std::vector<Placement>>();
		placements->reserve(instances.size());
		for (const auto& instance : instances) {
			if (instance.colors && instance.Still() && Placed(instance.world))
				placements->push_back({ instance.world, instance.mesh->bounds, instance.mesh->firstNode, instance.mesh->firstTriangle, instance.colors->first, instance.flags, instance.room });
		}
		workers->Push([this, placements, complete, built = generation.load(), index = ++stillRequests] {
			auto still = std::make_unique<StillTree>();
			try {
				still->tree = BuildTree(*placements, false);
				MoveBvh(still->tree.nodes, kStillNodes, kFirstStill);
				still->generation = built;
			} catch (const std::exception& error) {
				// Generation 0 is dropped, and the last tree stays in use
				logger::error("[RTGI] Cannot build the tree of {} objects: {}", placements->size(), error.what());
			}
			still->index = index;
			still->complete = complete;
			std::lock_guard lock(resultMutex);
			stillResult = std::move(still);
		},
			// The first tree of a scene comes after its meshes, so that no light of a half loaded scene is shown
			settled);
	}

	void SceneTracker::Place(const float3& a_eye, const PoseShaders& a_shaders, bool a_scenery, bool a_loose)
	{
		constexpr float kReach = 3500.0f;        // Distance up to which meshes are posed and loose objects are placed, in units
		constexpr float kKeep = 1.25f * kReach;  // Up to which a loose object keeps its copy of a mesh
		const auto start = Clock::now();
		if (a_scenery) {
			placeDue = false;
			movingPlacements.clear();
			hasWater = false;
			movers = 0;
		}
		loosePlacements.clear();
		posedMeshes.clear();
		poseBones.clear();
		poseTriangles.clear();
		poseLevels.clear();
		const auto place = [&](const Instance& a_instance, Placement a_placement) {
			if (!Placed(a_placement.world))
				return;
			a_placement.firstSample = a_instance.colors->first;
			a_placement.flags = a_instance.flags;
			a_placement.room = a_instance.room;
			(a_instance.Loose() ? loosePlacements : movingPlacements).push_back(a_placement);
		};
		const auto whole = [](const Instance& a_instance, const RE::NiTransform& a_world) {
			return Placement{ a_world, a_instance.mesh->bounds, a_instance.mesh->firstNode, a_instance.mesh->firstTriangle, 0, 0 };
		};
		// The last pose, moved with the skeleton since then
		const auto lastPose = [this](const Instance& a_instance) {
			auto placement = a_instance.pose;
			if (a_instance.skeleton && a_instance.posedIn != frame)
				placement.world = a_instance.skeleton->world * (a_instance.posedAt.Invert() * placement.world);
			return placement;
		};
		const auto distanceTo = [&](const Instance& a_instance) {
			const auto& bound = a_instance.geometry->worldBound;
			return float3::Distance({ bound.center.x, bound.center.y, bound.center.z }, a_eye) - bound.radius;
		};
		std::vector<std::pair<float, Instance*>> reached;
		for (auto& instance : instances) {
			if (instance.Loose()) {
				const float distance = distanceTo(instance);
				if (a_loose && instance.colors && !instance.hidden && distance < kReach)
					reached.emplace_back(distance, &instance);
				else if (!a_loose || instance.hidden || !(distance < kKeep))
					ReleaseCopy(instance);
				continue;
			}
			if (!a_scenery)
				continue;
			hasWater = hasWater || (instance.flags & kInstanceWater);
			movers += instance.moving;
			if (!instance.colors || instance.hidden || !instance.moving)
				continue;
			if (!instance.posed) {
				place(instance, whole(instance, instance.world));
				continue;
			}
			const float distance = distanceTo(instance);
			if (distance < kReach || (!instance.copied && std::isfinite(distance))) {
				reached.emplace_back(distance, &instance);
			} else if (instance.copied) {
				// Distant scenery keeps its last pose
				place(instance, lastPose(instance));
			}
		}
		std::ranges::sort(reached);
		if (a_shaders.triangles && a_shaders.nodes)
			ChoosePoses(reached);
		for (const auto& [distance, instance] : reached) {
			const bool loose = instance->Loose();
			if (loose && (loosePlacements.size() >= kMostLoose || !IsShown(*instance->geometry)))
				continue;
			const auto unposed = [&] { return whole(*instance, WorldOf(*instance->geometry, instance->skeleton.get())); };
			// Without a copy it would be in its rest pose
			if (!instance->posed) {
				place(*instance, unposed());
			} else if ((instance->poseDue && Pose(*instance)) || instance->copied) {
				place(*instance, lastPose(*instance));
			} else if (!loose) {
				place(*instance, unposed());
			}
		}
		if (a_scenery)
			statistics.moving = static_cast<std::uint32_t>(movingPlacements.size());
		statistics.loose = static_cast<std::uint32_t>(loosePlacements.size());
		statistics.posedMeshes = static_cast<std::uint32_t>(posedMeshes.size());

		if (a_scenery)
			movingRoot = UploadTree(std::span(movingPlacements).first(std::min<std::size_t>(movingPlacements.size(), kMostMoving)), kMovingNodes, 0);
		std::array roots{ BvhNode{}, stillRoot, movingRoot, UploadTree(loosePlacements, kLooseNodes, kMostMoving), BvhNode{} };
		static_assert(roots.size() == kMovingNodes);
		roots.front() = JoinBvhs(std::span(roots).subspan(1, 2));
		roots.back() = JoinBvhs(std::span(roots).subspan(1, 3));
		sceneNodes->UpdateRange(roots.data(), 0, sizeof(roots));
		RunPoses(a_shaders);
		statistics.movingMs = std::lerp(statistics.movingMs, static_cast<float>(MillisecondsSince(start)), 0.05f);
	}

	BvhNode SceneTracker::UploadTree(std::span<const Placement> a_placements, std::uint32_t a_firstNode, std::uint32_t a_firstInstance)
	{
		auto [nodes, placed] = BuildTree(a_placements, true);
		MoveBvh(nodes, a_firstNode, a_firstInstance);
		sceneNodes->UpdateRange(nodes.data() + 1, a_firstNode * sizeof(BvhNode), (nodes.size() - 1) * sizeof(BvhNode));
		sceneInstances->UpdateRange(placed.data(), a_firstInstance * sizeof(BvhInstance), placed.size() * sizeof(BvhInstance));
		return nodes.front();
	}

	// Decides which meshes get a new pose in this frame. Each character has an interval that grows with its distance. Those
	// whose interval is over are posed, and further ones ahead of time while the frame has less to do than the average one, which
	// spreads the work evenly. The meshes of a character share a pose, or its armour would come apart from its body
	void SceneTracker::ChoosePoses(std::span<const std::pair<float, Instance*>> a_nearest)
	{
		constexpr float kEveryFrame = 350.0f;               // Distance up to which characters are posed in every frame, in units
		constexpr float kLongest = 8.0f;                    // Longest interval, in frames
		constexpr float kScenery = 6.0f;                    // Shortest one of scenery. The probes do not need every pose of a banner
		constexpr std::uint32_t kMostTriangles = 1u << 17;  // Posed per frame
		struct Skeleton
		{
			float overdue = 0.0f;  // Frames since the last pose, relative to the interval
			std::uint32_t triangles = 0;
			std::vector<Instance*> parts;
		};
		std::vector<Skeleton> skeletons;
		std::unordered_map<const RE::NiAVObject*, std::size_t> indices;
		float average = 0.0f;
		for (const auto& [distance, instance] : a_nearest) {
			instance->poseDue = false;
			if (!instance->posed || (instance->Loose() && !IsShown(*instance->geometry)))
				continue;
			const auto [it, added] = indices.try_emplace(instance->skeleton.get(), skeletons.size());
			if (added)
				skeletons.emplace_back();
			auto& skeleton = skeletons[it->second];
			const float interval = std::clamp(distance / kEveryFrame, instance->Loose() ? 1.0f : kScenery, kLongest);
			skeleton.overdue = std::max(skeleton.overdue, instance->dueIn ? static_cast<float>(frame - instance->dueIn) / interval : FLT_MAX);
			skeleton.triangles += instance->mesh->triangleCount;
			skeleton.parts.push_back(instance);
			average += static_cast<float>(instance->mesh->triangleCount) / interval;
		}
		std::ranges::stable_sort(skeletons, std::greater{}, &Skeleton::overdue);
		std::uint32_t triangles = 0;
		for (const auto& skeleton : skeletons) {
			const bool due = skeleton.overdue >= 1.0f;
			// One that is larger than the limit still gets its turn
			if (!(due && !triangles) && static_cast<float>(triangles + skeleton.triangles) > (due ? static_cast<float>(kMostTriangles) : average))
				continue;
			triangles += skeleton.triangles;
			for (auto* part : skeleton.parts) {
				part->poseDue = true;
				part->dueIn = frame;
			}
		}
	}

	// Reads the pose of a mesh and queues its triangles and nodes. False if it has no valid pose
	bool SceneTracker::Pose(Instance& a_instance)
	{
		constexpr std::uint32_t kGroup = 64, kRows = 3;
		const auto& mesh = *a_instance.mesh;
		const auto* skin = a_instance.geometry->GetGeometryRuntimeData().skinInstance.get();
		// After a mod replaced the skin, the mesh is out of date until the next walk
		if (!skin || !skin->skinData || !skin->boneWorldTransforms || skin->skinPartition != a_instance.partition || !SkeletonOf(*a_instance.geometry))
			return false;
		const auto count = skin->skinData->GetBoneCount();
		const auto firstBone = static_cast<std::uint32_t>(poseBones.size());
		poseBones.resize(firstBone + static_cast<std::size_t>(count) * kRows);
		// Relative to a point nearby, as float precision is low far from the world's origin
		const auto origin = a_instance.geometry->worldBound.center;
		Bounds posed;
		for (const auto& [bone, bounds] : mesh.bones) {
			const auto* world = bone < count ? skin->boneWorldTransforms[bone] : nullptr;
			const auto matrix = world ? *world * skin->skinData->GetBoneDataSkinToBone(bone) : RE::NiTransform{};
			if (!world || !IsFinite(matrix)) {
				poseBones.resize(firstBone);
				return false;
			}
			const float3 center = (bounds.min + bounds.max) * 0.5f, half = (bounds.max - bounds.min) * 0.5f;
			const float3 offset(matrix.translate.x - origin.x, matrix.translate.y - origin.y, matrix.translate.z - origin.z);
			Bounds box;
			for (std::uint32_t axis = 0; axis < kRows; ++axis) {
				const auto& rotation = matrix.rotate.entry[axis];
				const float3 row(rotation[0] * matrix.scale, rotation[1] * matrix.scale, rotation[2] * matrix.scale);
				const float start = (&offset.x)[axis];
				poseBones[firstBone + bone * kRows + axis] = { row.x, row.y, row.z, start };
				const float middle = row.Dot(center) + start;
				const float reach = std::abs(row.x) * half.x + std::abs(row.y) * half.y + std::abs(row.z) * half.z;
				(&box.min.x)[axis] = middle - reach;
				(&box.max.x)[axis] = middle + reach;
			}
			posed.Add(box);
		}
		if (!a_instance.copied) {
			MakeRoom(mesh.nodeCount, mesh.triangleCount, 0, 0);
			a_instance.pose.firstNode = nodePool->Allocate(mesh.nodeCount);
			a_instance.pose.firstTriangle = trianglePool->Allocate(mesh.triangleCount);
			a_instance.copied = true;
		}
		a_instance.pose.world = {};
		a_instance.pose.world.translate = origin;
		a_instance.pose.bounds = posed;
		a_instance.posedAt = a_instance.skeleton ? a_instance.skeleton->world : RE::NiTransform{};
		a_instance.posedIn = frame;

		const auto index = static_cast<std::uint32_t>(posedMeshes.size());
		const auto levels = static_cast<std::uint32_t>(mesh.levels.size()) - 1;
		posedMeshes.push_back({ firstBone, mesh.firstSkin, a_instance.pose.firstNode, a_instance.pose.firstTriangle, static_cast<std::uint32_t>(poseLevels.size()), levels });
		for (std::uint32_t first = 0; first < mesh.triangleCount; first += kGroup)
			poseTriangles.push_back({ mesh.firstTriangle + first, a_instance.pose.firstTriangle + first, std::min(kGroup, mesh.triangleCount - first), index });
		// A node's bounds come from its children
		for (auto level = levels; level-- > 0;)
			poseLevels.push_back({ mesh.firstNode + mesh.levels[level], a_instance.pose.firstNode + mesh.levels[level], mesh.levels[level + 1] - mesh.levels[level], index });
		return true;
	}

	void SceneTracker::RunPoses(const PoseShaders& a_shaders)
	{
		if (posedMeshes.empty()) {
			for (const char* pass : kPosePasses)
				globals::profiler->MarkPassSkipped(pass);
			return;
		}
		const auto groups = static_cast<UINT>(poseTriangles.size());
		poseTriangles.insert(poseTriangles.end(), poseLevels.begin(), poseLevels.end());
		UploadDynamic(poseBatchBuffer, poseBatchCapacity, poseTriangles, "RTGI::PoseBatches");
		UploadDynamic(posedMeshBuffer, posedMeshCapacity, posedMeshes, "RTGI::PosedMeshes");
		UploadDynamic(poseBoneBuffer, poseBoneCapacity, poseBones, "RTGI::PoseBones");

		auto* context = globals::d3d::context;
		std::array<ID3D11ShaderResourceView*, 7> views{ poseBatchBuffer->SRV(), posedMeshBuffer->SRV(), nullptr, nullptr, nullptr, poseBoneBuffer->SRV(), skinPool->SRV() };
		std::array<ID3D11UnorderedAccessView*, 2> outputs{ nodePool->UAV(), trianglePool->UAV() };
		context->CSSetShaderResources(0, static_cast<UINT>(views.size()), views.data());
		context->CSSetUnorderedAccessViews(0, static_cast<UINT>(outputs.size()), outputs.data(), nullptr);
		poseConstants->Update(DirectX::XMUINT4{ groups, std::ranges::max(posedMeshes, {}, &PosedMesh::levels).levels, 0, 0 });
		ID3D11Buffer* constants = poseConstants->CB();
		context->CSSetConstantBuffers(0, 1, &constants);
		globals::profiler->BeginPass(kPosePasses[0]);
		context->CSSetShader(a_shaders.triangles, nullptr, 0);
		context->Dispatch(groups, 1, 1);
		globals::profiler->EndPass();
		globals::profiler->BeginPass(kPosePasses[1]);
		context->CSSetShader(a_shaders.nodes, nullptr, 0);
		context->Dispatch(static_cast<UINT>(posedMeshes.size()), 1, 1);
		globals::profiler->EndPass();
		views = {};
		outputs = {};
		ID3D11Buffer* none = nullptr;
		context->CSSetShaderResources(0, static_cast<UINT>(views.size()), views.data());
		context->CSSetUnorderedAccessViews(0, static_cast<UINT>(outputs.size()), outputs.data(), nullptr);
		context->CSSetConstantBuffers(0, 1, &none);
		context->CSSetShader(nullptr, nullptr, 0);
	}

	void SceneTracker::MakeRoom(std::uint32_t a_nodes, std::uint32_t a_triangles, std::uint32_t a_vertices, std::uint32_t a_skin)
	{
		const auto fits = [&](std::uint32_t a_times) {
			const auto fit = [&](const BufferPool& a_pool, std::uint32_t a_count) { return !a_count || a_pool.Fits(a_count * a_times); };
			return fit(*nodePool, a_nodes) && fit(*trianglePool, a_triangles) && fit(*vertexPool, a_vertices) && fit(*skinPool, a_skin);
		};
		if (fits(1))
			return;
		std::vector<std::pair<std::uint64_t, std::uint64_t>> unused;  // Since when, and the key
		for (const auto& [key, mesh] : meshes) {
			// The traced still tree may still refer to a mesh that has just lost its last user
			if (!mesh->users && mesh->until <= stillReceived)
				unused.emplace_back(mesh->unusedSince, key);
		}
		std::ranges::sort(unused);
		// Makes room for a few more at once, as such a search takes a while and more meshes usually follow
		constexpr std::uint32_t kMeshes = 16;
		for (const auto key : unused | std::views::values) {
			if (fits(kMeshes))
				return;
			const auto it = meshes.find(key);
			const auto& mesh = *it->second;
			nodePool->Free(mesh.firstNode, mesh.nodeCount);
			trianglePool->Free(mesh.firstTriangle, mesh.triangleCount);
			vertexPool->Free(mesh.firstVertex, mesh.vertexCount);
			if (!mesh.levels.empty())
				skinPool->Free(mesh.firstSkin, mesh.vertexCount);
			{
				std::lock_guard lock(resultMutex);
				loadedMeshes.erase(mesh.hash);
			}
			meshes.erase(it);
		}
	}
}
