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
		constexpr double kUrgentWalkMs = 2.0;           // Time budget per frame after a cell change, in place of the object count
		constexpr std::uint32_t kUrgentFrames = 600;    // Maximum duration of that
		constexpr std::uint32_t kTransformShare = 8;    // Interval in frames at which transforms of still objects are checked
		// The nodes of the scene are the common root, the roots of the still and the moving tree, the other nodes of the moving
		// tree and those of the still tree. The instances of the moving tree are also before the others
		constexpr std::uint32_t kMostMoving = 2048;                                           // Instances in the moving tree
		constexpr std::uint32_t kMovingNodes = 3, kStillNodes = kMovingNodes + 256 + 32 + 4;  // First ones. A tree of n leaves has n / 8 + n / 64 + ... nodes
		constexpr std::uint64_t kMovingFrames = 240;                                          // Frames without movement after which an object counts as still
		constexpr std::uint32_t kUploadBytesPerFrame = 6 << 20;                               // Mesh data uploaded per frame
		constexpr std::uint32_t kBakesPerFrame = 96;
		constexpr UINT kBakeTextures = 5;  // First texture register of BakeCS.hlsl
		constexpr double kTexturePatienceMs = 10000.0;
		constexpr std::uint64_t kKeepUnusedFrames = 1800;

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

		std::int64_t Now()
		{
			LARGE_INTEGER counter;
			QueryPerformanceCounter(&counter);
			return counter.QuadPart;
		}

		double MillisecondsSince(std::int64_t a_start)
		{
			static const double scale = [] {
				LARGE_INTEGER frequency;
				QueryPerformanceFrequency(&frequency);
				return 1000.0 / static_cast<double>(frequency.QuadPart);
			}();
			return static_cast<double>(Now() - a_start) * scale;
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

		// Mirrors IsPBRShaderProperty in TruePBR.cpp
		bool IsPBR(const RE::BSShaderProperty& a_property)
		{
			return a_property.flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexLighting) &&
			       (IsMaterialOfType<BSLightingShaderMaterialPBR>(a_property.material) || IsMaterialOfType<BSLightingShaderMaterialPBRLandscape>(a_property.material));
		}

		// Packs the projected snow of an object: the cosine above which faces are snowy, with the average of the shader's
		// noise, and the snow colour, with the average of its texture
		std::uint32_t SnowOf(const RE::BSGeometry& a_geometry, const RE::BSLightingShaderProperty& a_property)
		{
			constexpr float kMeanNoise = 0.37f, kMeanTexture = 0.81f;  // Averages of the game's textures
			const auto& linearLighting = globals::features::linearLighting;
			const auto& given = a_property.projectedUVParams;  // red: noise amount, green: bias, blue: noise scale, alpha: minimum cosine
			const float steep = std::clamp(given.alpha + (1.0f - given.alpha) * (given.green + given.red * kMeanNoise), 0.0f, 1.0f);
			const auto& tint = a_property.projectedUVColor;
			const bool linear = linearLighting.IsLinearLightingActive();
			auto color = linearLighting.SRGBToWorking({ tint.red, tint.green, tint.blue });
			float texture = linear ? std::pow(kMeanTexture, 1.8f) : kMeanTexture;
			// True PBR has its own rule: the tint is linear already and the material scales it. Mirrors Lighting.hlsl
			const auto* scale = IsMaterialOfType<BSLightingShaderMaterialPBR>(a_property.material) ? &static_cast<const BSLightingShaderMaterialPBR*>(a_property.material)->GetProjectedMaterialBaseColorScale() : globals::features::truePBR.GetHybridMaterialScale(&a_geometry);
			if (scale) {
				constexpr float kLightingScale = 0.65f;  // Mirrors Color::PBRLightingScale
				const auto part = [&](float a_tint, float a_scale) { return linear ? a_tint * std::pow(std::max(a_scale, 0.0f), 2.2f) : a_tint * a_scale * kLightingScale; };
				color = { part(tint.red, (*scale)[0]), part(tint.green, (*scale)[1]), part(tint.blue, (*scale)[2]) };
				if (linearLighting.IsACEScgActive())
					Util::ColorSpace::SRGBGamutToAP1(&color.red);
				texture = linear ? std::pow(kMeanTexture, 2.2f) : kMeanTexture;
			}
			const auto part = [&](float a_value, float a_most) { return static_cast<std::uint32_t>(std::sqrt(std::clamp(a_value * texture, 0.0f, 1.0f)) * a_most + 0.5f); };
			// Snow is normally masked by vertex alpha, but trees store their wind weight there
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
		constexpr float kPlanePeak = 2.25f;  // Light in the middle relative to the mean. Mirrors BakeCS.hlsl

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

		float EffectOpacity(const RE::BSGeometry& a_geometry, const RE::BSShaderProperty& a_property, const RE::BSEffectShaderMaterial& a_material)
		{
			float opacity = a_property.alpha * a_material.baseColor.alpha;
			// Falloff depends on the view angle: use the average, or the facing value for billboards
			if (a_property.flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kFalloff))
				opacity *= std::clamp(PlanesOf(a_geometry) ? a_material.falloffStartOpacity : (a_material.falloffStartOpacity + a_material.falloffStopOpacity) * 0.5f, 0.0f, 1.0f);
			return opacity;
		}

		constexpr float kGameGamma = 1.6f;  // Mirrors GAME_GAMMA in TransferFunctions.hlsli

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
				light *= EffectOpacity(a_geometry, *property, *material);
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

		// Bit mask of the visible skin partitions. Armour hides the body parts beneath it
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

		// Key of a mesh: the address of its data, and for posed meshes also the visible partitions
		std::uint64_t ShapeOf(RE::BSGeometry& a_geometry, const RE::BSGraphics::TriShape& a_renderer, bool a_posed)
		{
			auto shape = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&a_renderer));
			auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get();
			if (!a_posed || !skin)
				return shape;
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

		// Whether Havok moves the object, as it does clutter, weapons and dropped items. Doors and mill wheels are animated,
		// so they are scenery
		bool IsPhysical(const RE::NiAVObject& a_object)
		{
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
			std::uint32_t tint;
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
			float colorScale;
			std::uint32_t pad;
			std::array<float4, 16> pointPlaces;
			std::array<float4, 16> pointTints;
		};

		void UploadDynamic(std::unique_ptr<Buffer>& a_buffer, std::uint32_t& a_capacity, const void* a_data, std::size_t a_count, std::uint32_t a_stride, const char* a_name)
		{
			const auto count = static_cast<std::uint32_t>(a_count);
			if (!a_buffer || a_capacity < count) {
				constexpr std::uint32_t kMinCapacity = 4096;
				a_capacity = std::max(count + count / 2, kMinCapacity);
				D3D11_BUFFER_DESC desc{};
				desc.Usage = D3D11_USAGE_DYNAMIC;
				desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
				desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
				desc.StructureByteStride = a_stride;
				desc.ByteWidth = a_stride * a_capacity;
				a_buffer = std::make_unique<Buffer>(desc, nullptr, a_name);
				D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
				srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
				srv.Buffer.NumElements = a_capacity;
				a_buffer->CreateSRV(srv);
			}
			auto* context = globals::d3d::context;
			D3D11_MAPPED_SUBRESOURCE mapped{};
			DX::ThrowIfFailed(context->Map(a_buffer->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
			std::memcpy(mapped.pData, a_data, a_count * a_stride);
			context->Unmap(a_buffer->resource.get(), 0);
		}

		// Replaces a buffer that is too small. The contents are lost
		void Reserve(std::unique_ptr<Buffer>& a_buffer, std::uint32_t& a_capacity, std::uint32_t a_count, std::uint32_t a_stride, const char* a_name)
		{
			if (a_buffer && a_capacity >= a_count)
				return;
			a_capacity = a_count + a_count / 2;
			D3D11_BUFFER_DESC desc{};
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			desc.StructureByteStride = a_stride;
			desc.ByteWidth = a_stride * a_capacity;
			a_buffer = std::make_unique<Buffer>(desc, nullptr, a_name);
			D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srv.Buffer.NumElements = a_capacity;
			a_buffer->CreateSRV(srv);
		}

		template <class T>
		void UploadRange(const Buffer& a_buffer, std::uint32_t a_first, std::span<const T> a_data)
		{
			if (a_data.empty())
				return;
			const D3D11_BOX box{ a_first * static_cast<UINT>(sizeof(T)), 0, 0, static_cast<UINT>((a_first + a_data.size()) * sizeof(T)), 1, 1 };
			globals::d3d::context->UpdateSubresource(a_buffer.resource.get(), 0, &box, a_data.data(), 0, 0);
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
		samplePool = std::make_unique<BufferPool>("RTGI::Samples", 16u, 1u << 20, true);
		skinPool = std::make_unique<BufferPool>("RTGI::Skin", static_cast<std::uint32_t>(sizeof(SkinVertex)), 1u << 17, false);
		bakeConstants = std::make_unique<ConstantBuffer>(ConstantBufferDesc<BakeConstants>(), "RTGI::BakeCB");
		poseConstants = std::make_unique<ConstantBuffer>(ConstantBufferDesc<DirectX::XMUINT4>(), "RTGI::PoseCB");
		workers = std::make_unique<Workers>(std::clamp(std::thread::hardware_concurrency() / 4, 2u, 4u));
	}

	SceneTracker::~SceneTracker()
	{
		g_root = nullptr;
	}

	std::array<ID3D11ShaderResourceView*, 6> SceneTracker::Views() const
	{
		return { sceneNodes ? sceneNodes->srv.get() : nullptr, sceneInstances ? sceneInstances->srv.get() : nullptr, nodePool->SRV(), trianglePool->SRV(), samplePool->SRV(), glowBuffer ? glowBuffer->srv.get() : nullptr };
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
		Retire(RE::NiPointer<RE::NiRefObject>(a_instance.geometry.get()));
		Retire(RE::NiPointer<RE::NiRefObject>(a_instance.skeleton.get()));
		Retire(RE::NiPointer<RE::NiRefObject>(a_instance.partition.get()));
		for (const auto& texture : a_instance.material.textures)
			Retire(RE::NiPointer<RE::NiRefObject>(texture.get()));
	}

	void SceneTracker::EndFrame(bool a_loading)
	{
		if (!std::exchange(updated, false)) {
			// During loading, holding references would keep the old cell alive
			if (a_loading && !instances.empty())
				Reset();
			{
				std::lock_guard lock(resultMutex);
				std::erase_if(meshResults, [&](const MeshResult& a_result) {
					if (a_result.generation == generation)
						return false;
					Retire(RE::NiPointer<RE::NiRefObject>(a_result.geometry.get()));
					Retire(RE::NiPointer<RE::NiRefObject>(a_result.partition.get()));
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
		for (const auto& visit : walkStack)
			Retire(RE::NiPointer<RE::NiRefObject>(visit.get()));
		for (const auto& readback : readbacks) {
			Retire(RE::NiPointer<RE::NiRefObject>(readback.result->geometry.get()));
			Retire(RE::NiPointer<RE::NiRefObject>(readback.result->partition.get()));
		}
		instances.clear();
		instanceOf.clear();
		stillReceived = stillRequests;
		glowing.assign(1, nullptr);
		freeGlows.clear();
		meshOf.clear();
		shapeUses.clear();
		walkStack.clear();
		portalObjects.clear();
		waiting.clear();
		waitingDirty = false;
		{
			std::lock_guard lock(g_eventMutex);
			for (const auto& event : g_events)
				Retire(RE::NiPointer<RE::NiRefObject>(event.attached.get()));
			g_events.clear();
		}
		++generation;
		resetWalk = ++walkIndex;
		pendingMeshes = 0;
		readbacks.clear();
		stillDirty = true;
		discontinuity = true;
		settled = false;
		urgentFrames = kUrgentFrames;
		statistics.placed = 0;
		statistics.dynamicMeshes = 0;
		statistics.posedMeshes = 0;
	}

	void SceneTracker::Update(const BakeShaders& a_shaders, ID3D11SamplerState* a_sampler)
	{
		const auto start = Now();
		++frame;
		updated = true;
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
		DrainEvents();
		Walk();
		UpdateTransforms();
		ReceiveReadbacks();
		ReceiveMeshes();
		AssignData();
		Bake(a_shaders, a_sampler);
		ReceiveStill();
		RequestStill();
		UpdateGlows();
		constexpr std::uint64_t kEvictInterval = 64;
		if (frame % kEvictInterval == 0)
			EvictUnused();

		statistics.instances = static_cast<std::uint32_t>(instances.size());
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
				if (const auto it = instanceOf.find(event.detached); it != instanceOf.end() && !Reaches(event.detached, root))
					Remove(it->second);
				continue;
			}
			Retire(RE::NiPointer<RE::NiRefObject>(event.attached.get()));
			if (Reaches(event.attached.get(), root)) {
				// The walk skips hidden subtrees and starts at objRoot, so check the ancestors for both
				bool traced = false;
				for (const auto* parent = event.attached->parent; parent; parent = parent->parent) {
					if (parent->GetFlags().any(RE::NiAVObject::Flag::kHidden)) {
						traced = false;
						break;
					}
					if (parent == tes->objRoot)
						traced = true;
				}
				if (!traced)
					continue;
				stack.push_back(event.attached);
				while (!stack.empty()) {
					const auto visit = std::move(stack.back());
					stack.pop_back();
					VisitObject(visit, stack, true);
					Retire(RE::NiPointer<RE::NiRefObject>(visit.get()));
				}
			}
		}
	}

	void SceneTracker::PushRoots()
	{
		auto* tes = globals::game::tes;
		portalObjects.clear();
		if (tes->objRoot)
			walkStack.emplace_back(tes->objRoot);
		// In cells with room bounds, objects that span several rooms have no parent and are only listed in the portal graph
		tes->ForEachCell([&](RE::TESObjectCELL* a_cell) {
			const auto* loaded = a_cell ? a_cell->GetRuntimeData().loadedData : nullptr;
			const auto* graph = loaded ? loaded->portalGraph.get() : nullptr;
			if (!graph)
				return;
			for (const auto& object : graph->alwaysRenderChildren) {
				if (!object || object->parent)
					continue;
				portalObjects.push_back(object.get());
				VisitObject(object, walkStack, false);
				Retire(RE::NiPointer<RE::NiRefObject>(object.get()));
			}
		});
	}

	void SceneTracker::Walk()
	{
		const auto start = Now();
		const bool urgent = urgentFrames != 0;
		if (urgent)
			--urgentFrames;
		if (walkStack.empty()) {
			PushRoots();
			walkFrame = 0;
			walkedObjects = 0;
		}
		++walkFrame;
		const auto* root = g_root.load();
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
			const RE::NiAVObject* top = visit.get();
			while (top != root && top->parent)
				top = top->parent;
			if (top == root || std::ranges::contains(portalObjects, top))
				VisitObject(visit, walkStack, false);
			Retire(RE::NiPointer<RE::NiRefObject>(visit.get()));
		}
		walkedObjects += walked;
		if (!walkStack.empty())
			return;
		lastWalked = walkedObjects;
		statistics.walkFrames = walkFrame;
		for (std::size_t i = instances.size(); i-- > 0;) {
			if (instances[i].walk != walkIndex)
				Remove(i);
		}
		++walkIndex;
		if (settled)
			urgentFrames = 0;
	}

	void SceneTracker::VisitObject(const RE::NiPointer<RE::NiAVObject>& a_visit, std::vector<RE::NiPointer<RE::NiAVObject>>& a_stack, bool a_reported)
	{
		auto* object = a_visit.get();
		if (object->GetFlags().any(RE::NiAVObject::Flag::kHidden))
			return;
		if (auto* geometry = object->AsGeometry()) {
			VisitGeometry(*geometry, a_reported);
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

	bool SceneTracker::Accepts(RE::BSGeometry& a_geometry, bool a_posed, std::uint32_t& a_flags)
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
		if (!runtime.shaderProperty || !RendererOf(a_geometry) || (runtime.skinInstance && !a_posed && !IsTree(&a_geometry)))
			return false;
		const auto* property = runtime.shaderProperty.get();
		if (IsWater(a_geometry)) {
			if (!property->material || runtime.skinInstance)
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
		constexpr float kMinAlpha = 0.5f;
		if (!property->material || property->alpha < kMinAlpha)
			return false;
		if (const auto* alpha = runtime.alphaProperty.get()) {
			if (alpha->GetAlphaTesting())
				a_flags |= kInstanceAlphaTested;
			else if (alpha->GetAlphaBlending())
				return false;
		}
		if (property->flags.all(Flag::kProjectedUV, Flag::kSnow))
			a_flags |= SnowOf(a_geometry, static_cast<const RE::BSLightingShaderProperty&>(*property));
		else if (globals::features::interiorSun.IsMappedPane(a_geometry))
			a_flags |= kInstancePane;
		return true;
	}

	// Whether an effect emits light: additive effects and flames do, lit ones such as smoke and clouds do not. Those already
	// traced stay when their opacity is animated below the limits, as they would flicker otherwise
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
			if (property->flags.any(Flag::kExternalEmittance) || material->baseColorScale <= 1.0f || (!a_known && property->alpha * material->baseColor.alpha < kMinOpacity))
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
		material.paletteColor = base->greyscaleTexture && property->flags.any(Flag::kGrayscaleToPaletteColor);
		material.paletteAlpha = material.textureAlpha && base->greyscaleTexture && property->flags.any(Flag::kGrayscaleToPaletteAlpha);
		// Quantized, so that animated palettes are not baked again for every small change
		constexpr float kPaletteRows = 32.0f;
		const auto row = [](float a_place) { return std::round(std::clamp(a_place, 0.0f, 1.0f) * kPaletteRows) / kPaletteRows; };
		material.textures[material.textureCount++] = base->sourceTexture;
		if (material.paletteColor || material.paletteAlpha)
			material.textures[material.textureCount++] = base->greyscaleTexture;

		if (material.paletteColor)
			material.paletteRow = row(base->baseColor.red);
		if (material.paletteAlpha)
			material.paletteAlphaRow = row(EffectOpacity(a_geometry, *property, *base));

		material.key = 1ull << 14 | static_cast<std::uint64_t>(material.vertexColors) | static_cast<std::uint64_t>(material.vertexAlpha) << 1 |
		               static_cast<std::uint64_t>(material.textureAlpha) << 2 | static_cast<std::uint64_t>(material.paletteColor) << 3 |
		               static_cast<std::uint64_t>(material.paletteAlpha) << 4;
		// The baked colours of the planes depend on the billboard's mesh
		if (PlanesOf(a_geometry) && !IsParticles(a_geometry))
			material.key ^= std::rotl(reinterpret_cast<std::uintptr_t>(runtime.rendererData) * 0x9E3779B97F4A7C15ull, 17) & ~0x1FFFFFFull;
		// Palettes are often animated, so each of these effects has its own baked colours. VisitGeometry requests a new
		// bake when the palette row changes
		if (material.paletteColor || material.paletteAlpha)
			material.key ^= std::rotl(reinterpret_cast<std::uintptr_t>(&a_geometry) * 0x9E3779B97F4A7C15ull, 33) & ~0x1FFFFFFull;
		for (std::uint32_t i = 0; i < material.textureCount; ++i)
			material.key = std::rotl((material.key ^ reinterpret_cast<std::uintptr_t>(material.textures[i].get())) * 0x9E3779B97F4A7C15ull, 29);
		return material;
	}

	std::shared_ptr<const SceneTracker::BillboardShape> SceneTracker::ReadShape(RE::BSGeometry& a_geometry)
	{
		using Vertex = RE::BSGraphics::Vertex;
		auto* triangles = a_geometry.AsTriShape();
		const auto* renderer = a_geometry.GetGeometryRuntimeData().rendererData;
		if (!triangles || !renderer || !renderer->rawVertexData || !renderer->rawIndexData || a_geometry.GetGeometryRuntimeData().skinInstance)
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
			material.key = (1ull << 13 | static_cast<std::uint64_t>(material.color) << 32) ^ static_cast<std::uint64_t>(material.shallow) * 0x9E3779B97F4A7C15ull;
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
		material.physical = IsPBR(*property);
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
		material.key ^= static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(material.colorScale)) * 0x9E3779B97F4A7C15ull;
		for (const auto& texture : material.textures)
			material.key = std::rotl((material.key ^ reinterpret_cast<std::uintptr_t>(texture.get())) * 0x9E3779B97F4A7C15ull, 29);
		return material;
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
		const bool physical = !a_instance.material.effect && IsPBR(*property);
		if (!a_instance.glow) {
			// External emittance may be black now and lit later, so it always gets a slot
			const bool effect = a_instance.material.effect, outside = property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kExternalEmittance);
			if (!effect && ((physical && !a_instance.material.glowMap) || (!outside && ReadGlow(*a_instance.geometry) == float3{})))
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
		if (a_instance.material.effect)
			return a_flags | kInstanceEffect | a_instance.glow << kGlowPlaceShift;
		if (a_flags & kInstanceSnow)
			a_flags &= (1u << kSnowColorShift) - 1;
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
					more = static_cast<float>(KindOf(*geometry));
				else if (instance.colors)
					more = static_cast<float>(instance.colors->glow);
				now = { glow.x * particles.x * filled, glow.y * particles.y * filled, glow.z * particles.z * filled, more };
			}
			changed = changed || now != glowColors[i];
			glowColors[i] = now;
		}
		if (changed)
			UploadDynamic(glowBuffer, glowCapacity, glowColors.data(), glowColors.size(), sizeof(float4), "RTGI::GlowColors");
		statistics.glowing = static_cast<std::uint32_t>(glowing.size() - 1 - freeGlows.size());
	}

	void SceneTracker::VisitGeometry(RE::BSGeometry& a_geometry, bool a_reported)
	{
		std::uint32_t flags = 0;
		const auto it = instanceOf.find(&a_geometry);
		const bool effect = !IsCharacter(&a_geometry) && AddsLight(a_geometry, it != instanceOf.end()), posed = !effect && IsPosed(a_geometry);
		if (!effect && !Accepts(a_geometry, posed, flags)) {
			if (it != instanceOf.end())
				Remove(it->second);
			return;
		}
		const bool dynamic = !effect && !(flags & kInstanceWater) && (IsCharacter(&a_geometry) || IsPhysical(a_geometry));
		const auto planes = effect ? PlanesOf(a_geometry) : 0;
		auto* renderer = planes ? PlaneShape(planes) : RendererOf(a_geometry);
		const auto shape = ShapeOf(a_geometry, *renderer, posed);
		auto material = effect ? ReadEffect(a_geometry) : ReadMaterial(a_geometry, it != instanceOf.end() ? &instances[it->second].material : nullptr);
		if (it != instanceOf.end()) {
			auto& known = instances[it->second];
			known.walk = walkIndex;
			if (known.shape == shape && known.posed == posed && known.dynamic == dynamic && known.material.key == material.key) {
				if (known.material.paletteRow != material.paletteRow || known.material.paletteAlphaRow != material.paletteAlphaRow) {
					known.material.paletteRow = material.paletteRow;
					known.material.paletteAlphaRow = material.paletteAlphaRow;
					// The old colours stay in use until the new ones replace them
					if (known.colors)
						known.colors->baked = known.colors->partial = false;
				}
				flags = PlaceGlow(known, flags);
				if (known.flags != flags) {
					known.flags = flags;
					stillDirty = stillDirty || known.Still();
				}
				return;
			}
			Remove(it->second);
		} else if (!a_reported && walkIndex > resetWalk + 1) {
			++statistics.corrected;
		}

		Instance instance;
		instance.geometry.reset(&a_geometry);
		instance.renderer = renderer;
		instance.shape = shape;
		instance.posed = posed;
		instance.dynamic = dynamic;
		instance.material = std::move(material);
		instance.skeleton.reset(SkeletonOf(a_geometry));
		if (const auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get())
			instance.partition = skin->skinPartition;
		instance.planes = planes;
		instance.world = {};
		if (!planes)
			instance.world = WorldOf(a_geometry, instance.skeleton.get());
		else if (IsParticles(a_geometry))
			ReadParticles(instance);
		else {
			instance.material.shape = ReadShape(a_geometry);
			ReadBillboard(instance);
		}
		instance.flags = PlaceGlow(instance, flags);
		instance.walk = walkIndex;
		instance.moving = posed && !dynamic;
		instance.movingUntil = frame + kMovingFrames;
		instance.usable = (renderer->rawVertexData && renderer->rawIndexData) || (renderer->vertexBuffer && renderer->indexBuffer);
		if (!instance.usable)
			++statistics.unreadable;
		++shapeUses[shape];
		instanceOf[&a_geometry] = instances.size();
		waiting.push_back(instances.size());
		instances.push_back(std::move(instance));
	}

	void SceneTracker::ReleaseCopy(Instance& a_instance)
	{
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

	void SceneTracker::ReleaseData(Instance& a_instance)
	{
		ReleaseCopy(a_instance);
		if (a_instance.colors && --a_instance.colors->users == 0) {
			Release({ .firstSample = a_instance.colors->first, .sampleCount = a_instance.colors->count });
			colors.erase({ a_instance.mesh->hash, a_instance.material.key });
		}
		a_instance.colors = nullptr;
		if (a_instance.mesh && --a_instance.mesh->users == 0)
			a_instance.mesh->unusedSince = frame;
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
		// If the moving tree was full in the last frame, the object stays in the still tree, which is rebuilt and follows it
		// with a delay
		a_instance.moving = a_instance.moving || statistics.moving < kMostMoving;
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
			if (instance.posed || instance.dynamic)
				continue;
			if (instance.movingUntil > frame) {
				read(instance);
			} else if (instance.moving && !instance.restsIn) {
				// It stays in the moving tree until the still one contains it
				instance.restsIn = stillRequests + 1;
				stillDirty = true;
			}
		}
		const auto count = instances.size();
		for (std::size_t i = 0; i < (count + kTransformShare - 1) / kTransformShare; ++i) {
			auto& instance = instances[transformCursor++ % count];
			if (instance.movingUntil <= frame && !instance.posed && !instance.dynamic)
				read(instance);
		}
	}

	// Fits the planes to a particle system and averages the light of its particles. The planes only move when the particles
	// have clearly left them, as every move changes the trees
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
			color += ToLinear(float3(working.red, working.green, working.blue) * tint.alpha) * a_share;
		});
		if (area <= 0.0f) {
			// No particles at the moment: keep the planes but make them black
			a_instance.particles.w = 0.0f;
			if (a_instance.world.scale == 1.0f)
				a_instance.world.translate = a_instance.geometry->worldBound.center;
			return;
		}
		center /= area;
		color = ToScene(color / area);
		each([&](std::uint32_t, float, float a_share, const float3& a_place) { squares += a_share * float3::DistanceSquared(a_place, center); });
		const float radius = size / area + std::sqrt(squares / area);

		constexpr float kLeft = 0.35f, kShrunk = 0.6f, kGrown = 1.5f;
		auto& world = a_instance.world;
		const float3 known(world.translate.x, world.translate.y, world.translate.z);
		if (float3::Distance(known, center) > kLeft * world.scale || radius < kShrunk * world.scale || radius > kGrown * world.scale) {
			world.rotate = {};
			world.translate = { center.x, center.y, center.z };
			world.scale = radius;
			Move(a_instance);
		}
		// Scales the light so that the planes emit as much in total as the camera facing particles
		constexpr float kFollow = 0.25f;
		float filled = kQuadArea * area / (PlanesSeen(a_instance.planes) * world.scale * world.scale);
		// Alpha blended particles cover each other, so their light is limited
		if (const auto* alpha = system->GetGeometryRuntimeData().alphaProperty.get(); alpha && alpha->GetDestBlendMode() == RE::NiAlphaProperty::AlphaFunction::kInvSrcAlpha)
			filled = std::min(filled, 1.0f);
		const float4 now(color.x, color.y, color.z, kPlanePeak * filled);
		a_instance.particles = a_instance.particles.w > 0.0f ? float4::Lerp(a_instance.particles, now, kFollow) : now;
	}

	void SceneTracker::ReadBillboard(Instance& a_instance)
	{
		constexpr float kLeft = 0.35f, kShrunk = 0.6f, kGrown = 1.5f;
		const auto& bound = a_instance.geometry->worldBound;
		const float half = bound.radius * std::numbers::sqrt2_v<float> * 0.5f;
		auto& world = a_instance.world;
		if (world.translate.GetDistance(bound.center) > kLeft * world.scale || half < kShrunk * world.scale || half > kGrown * world.scale) {
			world.rotate = {};
			world.translate = bound.center;
			world.scale = half;
			Move(a_instance);
		}
		// Scales the light so that the planes emit as much in total as the mesh, including its overlapping layers
		constexpr float kMostLayers = 4.0f;
		const float scale = a_instance.geometry->world.scale;
		const float area = a_instance.material.shape ? a_instance.material.shape->area * scale * scale / (world.scale * world.scale) : kQuadArea;
		a_instance.particles.w = kPlanePeak * std::min(area, kMostLayers * kQuadArea) / PlanesSeen(a_instance.planes);
	}

	void SceneTracker::RequestMesh(Instance& a_instance)
	{
		meshOf[a_instance.shape] = 0;
		++pendingMeshes;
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

		if (auto* skin = a_instance.geometry->GetGeometryRuntimeData().skinInstance.get()) {
			// Triangles are split into partitions with few bones each, which share one vertex buffer
			const auto& partition = *skin->skinPartition;
			result->partition = skin->skinPartition;
			auto triangles = std::make_shared<std::vector<std::uint8_t>>();
			std::size_t positionBytes = 0;
			if (auto* dynamic = a_instance.geometry->AsDynamicTriShape()) {
				// The game may update the morphed positions at the same time, so copy them under its lock
				auto& kept = dynamic->GetDynamicTrishapeRuntimeData();
				RE::BSSpinLockGuard guard(kept.lock);
				positionBytes = partition.vertexCount * sizeof(float4);
				if (!kept.dynamicData || kept.dataSize < positionBytes) {
					++statistics.unreadable;
					--pendingMeshes;
					return;
				}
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
			if (source.vertices && source.triangleCount) {
				PushBuild(source, std::move(result), std::move(triangles));
			} else {
				++statistics.unreadable;
				--pendingMeshes;
			}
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
		if (source.vertices && source.indices) {
			PushBuild(source, std::move(result), nullptr);
			return;
		}

		// The landscape has no CPU copy, so read it back from the GPU
		const auto copy = [](REX::W32::ID3D11Buffer* a_from, std::uint32_t a_bytes, const char* a_name) {
			winrt::com_ptr<ID3D11Buffer> to;
			auto* from = REX::W32::AsReal(a_from);
			D3D11_BUFFER_DESC desc{};
			from->GetDesc(&desc);
			if (!a_bytes || desc.ByteWidth < a_bytes)
				return to;
			desc = { a_bytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
			DX::ThrowIfFailed(globals::d3d::device->CreateBuffer(&desc, nullptr, to.put()));
			Util::SetResourceName(to.get(), "%s", a_name);
			const D3D11_BOX box{ 0, 0, 0, a_bytes, 1, 1 };
			globals::d3d::context->CopySubresourceRegion(to.get(), 0, 0, 0, 0, from, 0, &box);
			return to;
		};
		constexpr std::uint32_t kTriangleBytes = 3 * sizeof(std::uint16_t);
		constexpr std::uint64_t kReadbackFrames = 3;
		Readback readback{ result, source, copy(a_instance.renderer->vertexBuffer, source.Stride() * source.vertexCount, "RTGI::VertexReadback"),
			copy(a_instance.renderer->indexBuffer, source.triangleCount * kTriangleBytes, "RTGI::IndexReadback"), frame + kReadbackFrames };
		if (readback.vertices && readback.indices) {
			++statistics.readBack;
			readbacks.push_back(std::move(readback));
		} else {
			++statistics.unreadable;
			--pendingMeshes;
		}
	}

	void SceneTracker::PushBuild(const MeshSource& a_source, std::shared_ptr<MeshResult> a_result, std::shared_ptr<std::vector<std::uint8_t>> a_storage)
	{
		workers->Push([this, a_source, a_result, a_storage] {
			if (a_result->generation == generation) {
				const auto start = Now();
				a_result->hash = a_source.ContentHash() | 1;
				{
					std::lock_guard lock(resultMutex);
					a_result->loaded = loadedMeshes.contains(a_result->hash);
				}
				if (!a_result->loaded)
					a_result->data = BuildMesh(a_source);
				a_result->milliseconds = static_cast<float>(MillisecondsSince(start));
			}
			std::lock_guard lock(resultMutex);
			meshResults.push_back(std::move(*a_result));
		});
	}

	void SceneTracker::ReceiveReadbacks()
	{
		auto* context = globals::d3d::context;
		while (!readbacks.empty() && readbacks.front().readyAt <= frame) {
			auto& readback = readbacks.front();
			D3D11_MAPPED_SUBRESOURCE vertices{}, indices{};
			const auto status = context->Map(readback.vertices.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &vertices);
			if (status == DXGI_ERROR_WAS_STILL_DRAWING)
				return;
			DX::ThrowIfFailed(status);
			DX::ThrowIfFailed(context->Map(readback.indices.get(), 0, D3D11_MAP_READ, 0, &indices));
			auto source = readback.source;
			const auto vertexBytes = static_cast<std::size_t>(source.Stride()) * source.vertexCount;
			const auto indexBytes = static_cast<std::size_t>(source.triangleCount) * 3 * sizeof(std::uint16_t);
			auto storage = std::make_shared<std::vector<std::uint8_t>>(vertexBytes + indexBytes);
			std::memcpy(storage->data(), vertices.pData, vertexBytes);
			std::memcpy(storage->data() + vertexBytes, indices.pData, indexBytes);
			context->Unmap(readback.vertices.get(), 0);
			context->Unmap(readback.indices.get(), 0);
			source.vertices = storage->data();
			source.indices = reinterpret_cast<const std::uint16_t*>(storage->data() + vertexBytes);
			PushBuild(source, std::move(readback.result), std::move(storage));
			readbacks.pop_front();
		}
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
			statistics.meshMs += result.milliseconds;
			Retire(RE::NiPointer<RE::NiRefObject>(result.geometry.get()));
			Retire(RE::NiPointer<RE::NiRefObject>(result.partition.get()));
			if (result.generation != generation)
				continue;
			--pendingMeshes;
			if (!result.data && !result.loaded)
				continue;
			if (result.data && !meshes.contains(result.hash)) {
				const auto& data = *result.data;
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
				if (instances[i].usable && !instances[i].colors)
					waiting.push_back(i);
			}
		}
		std::erase_if(waiting, [&](std::size_t a_index) {
			auto& instance = instances[a_index];
			if (!instance.usable || instance.colors)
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
			auto& entry = colors[{ instance.mesh->hash, instance.material.key }];
			if (!entry) {
				entry = std::make_unique<Colors>();
				const auto triangles = instance.mesh->triangleCount;
				entry->glow = instance.material.glowMap ? 2 * triangles : 0;
				entry->count = (instance.material.glowMap ? 3 : 2) * triangles;
				using Element = std::array<std::uint32_t, 4>;
				std::vector<Element> unbaked(entry->count);
				for (std::uint32_t i = 0; i < triangles; ++i) {
					unbaked[2 * i].fill(instance.material.color);
					unbaked[2 * i + 1].fill(0xFF0000u);  // The triangle's own normal (no tilt), and a snow mask of 1
				}
				if (instance.flags & kInstanceWater)
					unbaked[0][1] = instance.material.shallow;
				entry->first = samplePool->Allocate(entry->count);
				samplePool->Upload(entry->first, unbaked.data(), entry->count);
			}
			++entry->users;
			instance.colors = entry.get();
			stillDirty = stillDirty || instance.Still();
			return true;
		});
	}

	void SceneTracker::Bake(const BakeShaders& a_shaders, ID3D11SamplerState* a_sampler)
	{
		if (!a_shaders.objects || !a_shaders.landscape) {
			// Keeps the scene from counting as complete while its colours are placeholders
			statistics.pendingBakes = 1;
			return;
		}
		auto* context = globals::d3d::context;
		std::uint32_t baked = 0, pending = 0;
		for (auto& instance : instances) {
			if (!instance.colors || instance.colors->baked || !instance.material.textureCount)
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
				auto& entry = *instance.colors;
				if (!entry.missedSince)
					entry.missedSince = Now();
				const bool patient = MillisecondsSince(entry.missedSince) < kTexturePatienceMs;
				if (patient && !instance.dynamic)
					++pending;
				if (patient || entry.partial || instance.material.landscape || !textures[0])
					continue;
			}
			if (baked >= kBakesPerFrame) {
				++pending;
				continue;
			}
			if (!baked) {
				ID3D11UnorderedAccessView* output = samplePool->UAV();
				ID3D11ShaderResourceView* vertices = vertexPool->SRV();
				ID3D11ShaderResourceView* triangles = trianglePool->SRV();
				ID3D11Buffer* constants = bakeConstants->CB();
				context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
				context->CSSetShaderResources(0, 1, &vertices);
				context->CSSetShaderResources(3, 1, &triangles);
				context->CSSetConstantBuffers(0, 1, &constants);
				context->CSSetSamplers(0, 1, &a_sampler);
			}
			const auto& mesh = *instance.mesh;
			const auto& material = instance.material;
			const auto& entry = *instance.colors;
			context->CSSetShader(material.landscape ? a_shaders.landscape : a_shaders.objects, nullptr, 0);
			// Planes without a readable mesh show the mean of the whole texture
			static const BillboardShape kWholeTexture{ 0.0f, { float4(0.5f, 0.5f, 1.0f, 0.0f) }, { float4(1.0f, 1.0f, 1.0f, 1.0f) } };
			const auto& shape = material.shape ? *material.shape : kWholeTexture;
			const std::uint32_t points = !instance.planes ? 0 : material.shape ? BillboardShape::kPoints :
			                                                                     1;
			bakeConstants->Update(BakeConstants{ mesh.firstVertex, mesh.firstTriangle, mesh.triangleCount, entry.first, entry.glow ? entry.first + entry.glow : 0, material.textureCount,
				material.vertexColors, material.vertexAlpha, mesh.uvDensity, material.alphaTested, material.alphaThreshold / 255.0f, material.tint, material.modelNormals,
				material.effect, material.textureAlpha, material.paletteColor, material.paletteAlpha, material.paletteRow, material.paletteAlphaRow, material.linearTextures, points, material.physical, material.colorScale, 0,
				shape.places, shape.tints });
			context->CSSetShaderResources(kBakeTextures, static_cast<UINT>(textures.size()), textures.data());
			constexpr std::uint32_t kGroupSize = 64;
			context->Dispatch((mesh.triangleCount + kGroupSize - 1) / kGroupSize, 1, 1);
			instance.colors->baked = ready;
			instance.colors->partial = !ready;
			++baked;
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
		Reserve(sceneNodes, sceneNodeCapacity, kStillNodes + static_cast<std::uint32_t>(nodes.size()), sizeof(BvhNode), "RTGI::SceneNodes");
		Reserve(sceneInstances, sceneInstanceCapacity, kMostMoving + static_cast<std::uint32_t>(placed.size()), sizeof(BvhInstance), "RTGI::SceneInstances");
		stillRoot = nodes.front();
		UploadRange(*sceneNodes, kStillNodes, std::span<const BvhNode>(nodes).subspan(1));
		UploadRange<BvhInstance>(*sceneInstances, kMostMoving, placed);
		joined = false;
		for (auto& instance : instances) {
			if (instance.restsIn && instance.restsIn <= still->index) {
				instance.moving = false;
				instance.restsIn = 0;
			}
		}
		stillReceived = still->index;
		FreeReleased();
		statistics.placed = static_cast<std::uint32_t>(placed.size());
		++statistics.stillBuilds;
		statistics.stillMs = std::lerp(statistics.stillMs, still->milliseconds, 0.05f);
		settled = settled || (still->complete && still->index > lastUnbaked);
	}

	SceneTracker::InstanceTree SceneTracker::BuildTree(std::span<const Placement> a_placements, bool a_fast)
	{
		// Leaves room for the moving tree in the index range. A tree has fewer nodes than instances
		a_placements = a_placements.first(std::min<std::size_t>(a_placements.size(), BvhNode::kMostPlaces - kMostMoving));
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
			instance.firstNode = placement.firstNode;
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
				placements->push_back({ instance.world, instance.mesh->bounds, instance.mesh->firstNode, instance.mesh->firstTriangle, instance.colors->first, instance.flags });
		}
		workers->Push([this, placements, complete, built = generation.load(), index = ++stillRequests] {
			const auto start = Now();
			auto still = std::make_unique<StillTree>();
			still->tree = BuildTree(*placements, false);
			MoveBvh(still->tree.nodes, kStillNodes, kMostMoving);
			still->generation = built;
			still->index = index;
			still->complete = complete;
			still->milliseconds = static_cast<float>(MillisecondsSince(start));
			std::lock_guard lock(resultMutex);
			stillResult = std::move(still);
		},
			// The first tree of a scene comes after its meshes, so that no light of a half loaded scene is shown
			settled);
	}

	void SceneTracker::Place(const float3& a_eye, const PoseShaders& a_shaders, bool a_dynamic)
	{
		constexpr float kReach = 3500.0f;                   // Units. Mirrors Dynamic.hlsli
		constexpr float kKeep = 1.25f * kReach;             // Distance up to which the copy of a mesh is kept
		constexpr std::uint32_t kMostTriangles = 1u << 20;  // Posed per frame
		const auto start = Now();
		const bool poses = a_shaders.triangles && a_shaders.nodes;
		movingPlacements.clear();
		dynamicPlacements.clear();
		posedMeshes.clear();
		poseBones.clear();
		for (auto& batches : poseBatches)
			batches.clear();
		const auto place = [&](const Instance& a_instance, Placement a_placement) {
			if (!Placed(a_placement.world))
				return;
			a_placement.firstSample = a_instance.colors->first;
			a_placement.flags = a_instance.flags;
			if (a_instance.dynamic) {
				const auto* property = a_instance.geometry->GetGeometryRuntimeData().shaderProperty.get();
				a_placement.flags &= ~kInstanceSnowBits;
				if (property && property->flags.none(RE::BSShaderProperty::EShaderPropertyFlag::kTwoSided))
					a_placement.flags |= kInstanceOneSided;
			}
			(a_instance.dynamic ? dynamicPlacements : movingPlacements).push_back(a_placement);
		};
		const auto whole = [](const Instance& a_instance, const RE::NiTransform& a_world) {
			return Placement{ a_world, a_instance.mesh->bounds, a_instance.mesh->firstNode, a_instance.mesh->firstTriangle, 0, 0 };
		};
		std::vector<std::pair<float, Instance*>> reached;
		hasWater = false;
		for (auto& instance : instances) {
			hasWater = hasWater || (instance.flags & kInstanceWater);
			if (!instance.colors || !(instance.dynamic || instance.moving))
				continue;
			if (!instance.dynamic && !instance.posed) {
				place(instance, whole(instance, instance.world));
				continue;
			}
			const auto& bound = instance.geometry->worldBound;
			const float distance = float3::Distance({ bound.center.x, bound.center.y, bound.center.z }, a_eye) - bound.radius;
			if (instance.dynamic) {
				if (a_dynamic && distance < kReach)
					reached.emplace_back(distance, &instance);
				else if (!a_dynamic || !(distance < kKeep))
					ReleaseCopy(instance);
			} else if (distance < kReach || (!instance.copied && std::isfinite(distance))) {
				reached.emplace_back(distance, &instance);
			} else if (instance.copied) {
				// Distant scenery keeps its last pose
				place(instance, instance.pose);
			}
		}
		// The nearest first, as only so many triangles are posed
		std::ranges::sort(reached);
		std::uint32_t triangles = 0;
		for (const auto& [distance, instance] : reached) {
			if (!instance->posed) {
				place(*instance, whole(*instance, WorldOf(*instance->geometry, instance->skeleton.get())));
			} else if (poses && triangles + instance->mesh->triangleCount <= kMostTriangles && Pose(*instance)) {
				triangles += instance->mesh->triangleCount;
				place(*instance, instance->pose);
			} else if (!instance->dynamic) {
				place(*instance, instance->copied ? instance->pose : whole(*instance, WorldOf(*instance->geometry, instance->skeleton.get())));
			}
		}
		statistics.moving = static_cast<std::uint32_t>(movingPlacements.size());
		statistics.dynamicMeshes = static_cast<std::uint32_t>(dynamicPlacements.size());
		statistics.posedMeshes = static_cast<std::uint32_t>(posedMeshes.size());
		UploadMoving();
		if (!dynamicPlacements.empty()) {
			const auto tree = BuildTree(dynamicPlacements, true);
			UploadDynamic(dynamicNodes, dynamicNodeCapacity, tree.nodes.data(), tree.nodes.size(), sizeof(BvhNode), "RTGI::DynamicNodes");
			UploadDynamic(dynamicInstances, dynamicInstanceCapacity, tree.instances.data(), tree.instances.size(), sizeof(BvhInstance), "RTGI::DynamicInstances");
		}
		RunPoses(a_shaders);
		statistics.dynamicMs = std::lerp(statistics.dynamicMs, static_cast<float>(MillisecondsSince(start)), 0.05f);
	}

	// Builds the moving tree and joins it with the still one
	void SceneTracker::UploadMoving()
	{
		if (joined && movingPlacements.empty())
			return;
		auto [nodes, placed] = BuildTree(std::span(movingPlacements).first(std::min<std::size_t>(movingPlacements.size(), kMostMoving)), true);
		MoveBvh(nodes, kMovingNodes, 0);
		const std::array roots{ JoinBvhs(stillRoot, nodes.front()), stillRoot, nodes.front() };
		UploadRange<BvhNode>(*sceneNodes, 0, roots);
		UploadRange(*sceneNodes, kMovingNodes, std::span<const BvhNode>(nodes).subspan(1));
		UploadRange<BvhInstance>(*sceneInstances, 0, placed);
		joined = movingPlacements.empty();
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
			a_instance.pose.firstNode = nodePool->Allocate(mesh.nodeCount);
			a_instance.pose.firstTriangle = trianglePool->Allocate(mesh.triangleCount);
			a_instance.copied = true;
		}
		a_instance.pose.world = {};
		a_instance.pose.world.translate = origin;
		a_instance.pose.bounds = posed;

		const auto index = static_cast<std::uint32_t>(posedMeshes.size());
		posedMeshes.push_back({ firstBone, mesh.firstSkin, a_instance.pose.firstNode, a_instance.pose.firstTriangle });
		const auto queue = [&](std::size_t a_list, std::uint32_t a_from, std::uint32_t a_to, std::uint32_t a_begin, std::uint32_t a_end) {
			if (poseBatches.size() <= a_list)
				poseBatches.resize(a_list + 1);
			for (auto first = a_begin; first < a_end; first += kGroup)
				poseBatches[a_list].push_back({ a_from + first, a_to + first, std::min(kGroup, a_end - first), index });
		};
		queue(0, mesh.firstTriangle, a_instance.pose.firstTriangle, 0, mesh.triangleCount);
		for (std::size_t level = 0; level + 1 < mesh.levels.size(); ++level)
			queue(level + 1, mesh.firstNode, a_instance.pose.firstNode, mesh.levels[level], mesh.levels[level + 1]);
		return true;
	}

	void SceneTracker::RunPoses(const PoseShaders& a_shaders)
	{
		if (posedMeshes.empty())
			return;
		std::vector<PoseBatch> batches;
		std::vector<std::uint32_t> firsts;
		for (const auto& list : poseBatches) {
			firsts.push_back(static_cast<std::uint32_t>(batches.size()));
			batches.insert(batches.end(), list.begin(), list.end());
		}
		UploadDynamic(poseBatchBuffer, poseBatchCapacity, batches.data(), batches.size(), sizeof(PoseBatch), "RTGI::PoseBatches");
		UploadDynamic(posedMeshBuffer, posedMeshCapacity, posedMeshes.data(), posedMeshes.size(), sizeof(PosedMesh), "RTGI::PosedMeshes");
		UploadDynamic(poseBoneBuffer, poseBoneCapacity, poseBones.data(), poseBones.size(), sizeof(float4), "RTGI::PoseBones");

		auto* context = globals::d3d::context;
		std::array<ID3D11ShaderResourceView*, 7> views{ poseBatchBuffer->srv.get(), posedMeshBuffer->srv.get(), nullptr, nullptr, nullptr, poseBoneBuffer->srv.get(), skinPool->SRV() };
		std::array<ID3D11UnorderedAccessView*, 2> outputs{ nodePool->UAV(), trianglePool->UAV() };
		context->CSSetShaderResources(0, static_cast<UINT>(views.size()), views.data());
		context->CSSetUnorderedAccessViews(0, static_cast<UINT>(outputs.size()), outputs.data(), nullptr);
		const auto run = [&](std::size_t a_list) {
			if (poseBatches[a_list].empty())
				return;
			poseConstants->Update(DirectX::XMUINT4{ firsts[a_list], 0, 0, 0 });
			ID3D11Buffer* constants = poseConstants->CB();
			context->CSSetConstantBuffers(0, 1, &constants);
			context->Dispatch(static_cast<UINT>(poseBatches[a_list].size()), 1, 1);
		};
		globals::profiler->BeginPass("RTGI::PoseTriangles");
		context->CSSetShader(a_shaders.triangles, nullptr, 0);
		run(0);
		globals::profiler->EndPass();
		// A node's bounds come from its children, so the deepest level is first
		globals::profiler->BeginPass("RTGI::RefitNodes");
		context->CSSetShader(a_shaders.nodes, nullptr, 0);
		for (auto list = poseBatches.size(); list-- > 1;)
			run(list);
		globals::profiler->EndPass();
		views = {};
		outputs = {};
		ID3D11Buffer* none = nullptr;
		context->CSSetShaderResources(0, static_cast<UINT>(views.size()), views.data());
		context->CSSetUnorderedAccessViews(0, static_cast<UINT>(outputs.size()), outputs.data(), nullptr);
		context->CSSetConstantBuffers(0, 1, &none);
		context->CSSetShader(nullptr, nullptr, 0);
	}

	std::array<ID3D11ShaderResourceView*, 2> SceneTracker::DynamicViews() const
	{
		if (!statistics.dynamicMeshes)
			return {};
		return { dynamicNodes->srv.get(), dynamicInstances->srv.get() };
	}

	void SceneTracker::EvictUnused()
	{
		for (auto it = meshes.begin(); it != meshes.end();) {
			const auto& mesh = *it->second;
			if (mesh.users || frame - mesh.unusedSince < kKeepUnusedFrames) {
				++it;
				continue;
			}
			nodePool->Free(mesh.firstNode, mesh.nodeCount);
			trianglePool->Free(mesh.firstTriangle, mesh.triangleCount);
			vertexPool->Free(mesh.firstVertex, mesh.vertexCount);
			if (!mesh.levels.empty())
				skinPool->Free(mesh.firstSkin, mesh.vertexCount);
			{
				std::lock_guard lock(resultMutex);
				loadedMeshes.erase(mesh.hash);
			}
			it = meshes.erase(it);
		}
	}
}
