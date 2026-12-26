#include "SceneTracker.h"

#include "Features/LODBlending.h"
#include "Features/LinearLighting.h"
#include "TruePBR/BSLightingShaderMaterialPBR.h"
#include "TruePBR/BSLightingShaderMaterialPBRLandscape.h"
#include "Utils/D3D.h"

namespace RTGIScene
{
	namespace
	{
		constexpr std::uint32_t kMinWalkObjects = 400;           // Objects the walk reads a frame at least
		constexpr std::uint32_t kWalkFrames = 45;                // Frames a whole walk is spread over
		constexpr double kUrgentWalkMs = 2.0;                    // A frame's share after a change of place
		constexpr std::uint32_t kUrgentFrames = 600;             // How long that lasts at most
		constexpr std::uint32_t kTransformShare = 8;             // A still object's transform is read every this many frames
		constexpr std::uint64_t kMovingFrames = 240;             // An object counts as moving this long after it last did
		constexpr std::uint32_t kUploadBytesPerFrame = 6 << 20;  // Mesh data sent to the GPU a frame
		constexpr std::uint32_t kBakesPerFrame = 96;
		constexpr double kTexturePatienceMs = 10000.0;
		constexpr std::uint64_t kKeepUnusedFrames = 1800;

		// Broken physics can leave an object nowhere
		bool Placed(const RE::NiTransform& a_world)
		{
			float sum = a_world.scale + a_world.translate.x + a_world.translate.y + a_world.translate.z;
			for (const auto& row : a_world.rotate.entry)
				sum += row[0] + row[1] + row[2];
			return a_world.scale > 0.0f && std::isfinite(sum);
		}

		// What left is only named: its lights and effects must go when the engine lets them go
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

		// Subtrees are put together before they join the scene, so only what hangs from the world is reported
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

		// Other kinds of node override these but end in the base versions, so one detour each covers them all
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

		// Characters are lit by the probes but not traced
		bool IsCharacter(const RE::NiAVObject* a_object)
		{
			const auto* reference = a_object->GetUserData();
			return reference && reference->Is(RE::FormType::ActorCharacter);
		}

		// Trees stand on bones that only sway them
		bool IsTree(const RE::NiAVObject* a_object)
		{
			const auto* reference = a_object->GetUserData();
			const auto* base = reference ? reference->GetBaseObject() : nullptr;
			return base && base->Is(RE::FormType::Tree);
		}

		// As TruePBR marks them
		bool IsPhysical(const RE::BSShaderProperty& a_property)
		{
			return a_property.flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kMenuScreen);
		}

		// Where and in what colour the game lays snow on an object, as its shader has it: over what faces up by more than this
		// on average, in a tint of its own that its texture darkens
		std::uint32_t SnowOf(const RE::BSLightingShaderProperty& a_property)
		{
			constexpr float kMeanNoise = 0.37f, kMeanTexture = 0.81f;  // Of the game's textures
			const auto& linearLighting = globals::features::linearLighting;
			const auto& given = a_property.projectedUVParams;  // How much the noise counts, a bias, its scale, and the least cosine
			const float steep = std::clamp(given.alpha + (1.0f - given.alpha) * (given.green + given.red * kMeanNoise), 0.0f, 1.0f);
			const auto& tint = a_property.projectedUVColor;
			const auto color = linearLighting.SRGBToWorking({ tint.red, tint.green, tint.blue });
			const float texture = linearLighting.IsLinearLightingActive() ? std::pow(kMeanTexture, 1.8f) : kMeanTexture;
			const auto part = [&](float a_value, float a_most) { return static_cast<std::uint32_t>(std::sqrt(std::clamp(a_value * texture, 0.0f, 1.0f)) * a_most + 0.5f); };
			// The vertices of a tree hold how far the wind moves them instead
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

		// What turns to whoever looks is traced as crossed planes that hold its whole texture and reach from -1 to 1. Two
		// that stand upright are enough for what only turns about the vertical, else there is a third that lies flat
		constexpr std::uint32_t kPlaneVertices = 4, kPlaneTriangles = 2;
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

		// The area from which a ray meets any of them, on average over all directions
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
					constexpr std::array<std::uint16_t, 6> kCorners{ 0, 1, 2, 2, 1, 3 };
					for (std::uint16_t plane = 0; plane < 3; ++plane) {
						for (std::uint16_t corner = 0; corner < 4; ++corner) {
							const float u = static_cast<float>(corner & 1), v = static_cast<float>(corner >> 1);
							auto& vertex = vertices[plane * 4 + corner];
							vertex.position[(plane + 1) % 3] = 2.0f * u - 1.0f;
							vertex.position[(plane + 2) % 3] = 2.0f * v - 1.0f;
							// The texture stands upright on those that do
							vertex.uv[0] = DirectX::PackedVector::XMConvertFloatToHalf(plane == 1 ? v : u);
							vertex.uv[1] = DirectX::PackedVector::XMConvertFloatToHalf(1.0f - (plane == 1 ? u : v));
						}
						for (std::uint16_t i = 0; i < kCorners.size(); ++i)
							indices[plane * 6 + i] = static_cast<std::uint16_t>(plane * 4 + kCorners[i]);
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
			// By the angle it is seen from, of which there are many, but for what always faces whoever looks
			if (a_property.flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kFalloff))
				opacity *= std::clamp(PlanesOf(a_geometry) ? a_material.falloffStartOpacity : (a_material.falloffStartOpacity + a_material.falloffStopOpacity) * 0.5f, 0.0f, 1.0f);
			return opacity;
		}

		constexpr float kGameGamma = 1.6f;  // As GAME_GAMMA in TransferFunctions.hlsli

		// As ColorManagement::SceneToLinear and LinearToScene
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

		// The light an effect gives, but for what its textures and vertices say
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
			// Follows the time of day and the weather, or a light
			if (property->emittanceColor) {
				const auto tint = linearLighting.SRGBToWorking(*property->emittanceColor);
				const float influence = material->unk81 / 255.0f;
				light *= float3(std::lerp(1.0f, tint.red, influence), std::lerp(1.0f, tint.green, influence), std::lerp(1.0f, tint.blue, influence));
			}
			return light;
		}

		RE::BSGraphics::TriShape* RendererOf(RE::BSGeometry& a_geometry)
		{
			const auto& runtime = a_geometry.GetGeometryRuntimeData();
			if (!runtime.skinInstance)
				return runtime.rendererData;
			const auto* partition = runtime.skinInstance->skinPartition.get();
			return partition && partition->numPartitions ? partition->partitions[0].buffData : nullptr;
		}

		// The skin points at its skeleton without keeping it, so it is only trusted while it stands above the mesh
		RE::NiAVObject* SkeletonOf(RE::BSGeometry& a_geometry)
		{
			const auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get();
			return skin && skin->skinData && skin->rootParent && Reaches(&a_geometry, skin->rootParent) ? skin->rootParent : nullptr;
		}

		// A skinned mesh stands where its rest pose puts it
		RE::NiTransform WorldOf(RE::BSGeometry& a_geometry, const RE::NiAVObject* a_skeleton)
		{
			if (!a_skeleton)
				return a_geometry.world;
			return a_skeleton->world * a_geometry.GetGeometryRuntimeData().skinInstance->skinData->rootParentToSkin.Invert();
		}

		struct alignas(16) BakeConstants
		{
			std::uint32_t firstVertex;
			std::uint32_t firstColor;
			std::uint32_t vertexCount;
			std::uint32_t textureCount;
			std::uint32_t vertexColors;
			std::uint32_t vertexAlpha;
			float uvDensity;
			std::uint32_t alphaTested;
			std::uint32_t firstTriangle;
			std::uint32_t triangleCount;
			float alphaThreshold;
			std::uint32_t firstGlow;
			std::uint32_t effect;
			std::uint32_t textureAlpha;
			std::uint32_t paletteColor;
			std::uint32_t paletteAlpha;
			float paletteRow;
			float paletteAlphaRow;
			std::uint32_t pointCount;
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
		nodePool = std::make_unique<BufferPool>("RTGI::Nodes", static_cast<std::uint32_t>(sizeof(BvhNode)), 1u << 19, false);
		trianglePool = std::make_unique<BufferPool>("RTGI::Triangles", static_cast<std::uint32_t>(sizeof(BvhTriangle)), 1u << 20, false);
		vertexPool = std::make_unique<BufferPool>("RTGI::Vertices", static_cast<std::uint32_t>(sizeof(BakeVertex)), 1u << 20, false);
		colorPool = std::make_unique<BufferPool>("RTGI::Colors", 4u, 1u << 20, true);
		bakeConstants = std::make_unique<ConstantBuffer>(ConstantBufferDesc<BakeConstants>(), "RTGI::BakeCB");
		workers = std::make_unique<Workers>(std::clamp(std::thread::hardware_concurrency() / 4, 2u, 4u));
	}

	SceneTracker::~SceneTracker()
	{
		g_root = nullptr;
	}

	std::array<ID3D11ShaderResourceView*, 6> SceneTracker::Views() const
	{
		return { topLevelNodes->srv.get(), topLevelInstances->srv.get(), nodePool->SRV(), trianglePool->SRV(), colorPool->SRV(), glowBuffer ? glowBuffer->srv.get() : nullptr };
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
		for (const auto& texture : a_instance.material.textures)
			Retire(RE::NiPointer<RE::NiRefObject>(texture.get()));
	}

	void SceneTracker::EndFrame(bool a_loading)
	{
		if (!std::exchange(updated, false)) {
			// Nothing follows the scene meanwhile, so nothing may be kept for it
			if (a_loading && !instances.empty())
				Reset();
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
			entry->baked = false;
		discontinuity = true;
		settled = false;
	}

	void SceneTracker::Reset()
	{
		for (auto& instance : instances) {
			ReleaseData(instance);
			Retire(instance);
		}
		for (const auto& visit : walkStack)
			Retire(RE::NiPointer<RE::NiRefObject>(visit.get()));
		for (const auto& readback : readbacks)
			Retire(RE::NiPointer<RE::NiRefObject>(readback.result->geometry.get()));
		instances.clear();
		instanceOf.clear();
		glowing.assign(1, nullptr);
		freeGlows.clear();
		meshOf.clear();
		rendererUses.clear();
		walkStack.clear();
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
		topLevelDirty = true;
		stillDirty = true;
		discontinuity = true;
		settled = false;
		urgentFrames = kUrgentFrames;
		statistics.placed = 0;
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

		// Another worldspace or interior: nothing of the last place is left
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
		ReceiveTopLevel();
		RequestTopLevel();
		UpdateGlows();
		constexpr std::uint64_t kEvictInterval = 64;
		if (frame % kEvictInterval == 0)
			EvictUnused();

		statistics.instances = static_cast<std::uint32_t>(instances.size());
		statistics.meshes = static_cast<std::uint32_t>(meshes.size());
		statistics.triangles = trianglePool->Used();
		statistics.pendingMeshes = pendingMeshes;
		statistics.bytes = nodePool->Bytes() + trianglePool->Bytes() + vertexPool->Bytes() + colorPool->Bytes();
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
				// Some are only moved to another parent, or put back at once
				if (const auto it = instanceOf.find(event.detached); it != instanceOf.end() && !Reaches(event.detached, root))
					Remove(it->second);
				continue;
			}
			Retire(RE::NiPointer<RE::NiRefObject>(event.attached.get()));
			if (Reaches(event.attached.get(), root)) {
				// What its parents say of it: a walk from the root would have learned it on the way
				bool traced = false;
				for (const auto* parent = event.attached->parent; parent; parent = parent->parent) {
					if (parent->GetFlags().any(RE::NiAVObject::Flag::kHidden) || IsCharacter(parent)) {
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
		if (tes->objRoot)
			walkStack.emplace_back(tes->objRoot);
		// Where a cell is split into rooms, what reaches into several of them hangs from no parent: only its portal graph has it
		tes->ForEachCell([&](RE::TESObjectCELL* a_cell) {
			const auto* loaded = a_cell ? a_cell->GetRuntimeData().loadedData : nullptr;
			const auto* graph = loaded ? loaded->portalGraph.get() : nullptr;
			if (!graph)
				return;
			for (const auto& object : graph->alwaysRenderChildren) {
				if (!object || object->parent)
					continue;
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
		}
		++walkFrame;
		// About three objects are walked for each one traced
		const auto share = std::max(kMinWalkObjects, static_cast<std::uint32_t>(instances.size()) * 3 / kWalkFrames);
		constexpr std::uint32_t kClockInterval = 32;
		std::uint32_t walked = 0;
		while (!walkStack.empty()) {
			if (urgent ? walked % kClockInterval == kClockInterval - 1 && MillisecondsSince(start) > kUrgentWalkMs : walked >= share)
				break;
			const auto visit = std::move(walkStack.back());
			walkStack.pop_back();
			++walked;
			// A subtree that left since it was pushed is not the scene's any more
			if (visit->parent)
				VisitObject(visit, walkStack, false);
			Retire(RE::NiPointer<RE::NiRefObject>(visit.get()));
		}
		if (!walkStack.empty())
			return;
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
		if (!node || IsCharacter(object))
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

	bool SceneTracker::Accepts(RE::BSGeometry& a_geometry, std::uint32_t& a_flags)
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
		default:
			return false;
		}
		const auto& runtime = a_geometry.GetGeometryRuntimeData();
		if (!runtime.shaderProperty || !RendererOf(a_geometry) || (runtime.skinInstance && !IsTree(&a_geometry)))
			return false;
		const auto* property = runtime.shaderProperty.get();
		if (IsWater(a_geometry)) {
			if (!property->material || runtime.skinInstance)
				return false;
			// As the game's shader has it: what lies beneath is hidden at this distance, from a range before it on, by a power
			const auto& water = *static_cast<const RE::BSWaterShaderMaterial*>(property->material);
			const float depth = water.aboveWaterFogDistFar, range = water.unk15C, power = water.unk160;
			const auto pack = [](float a_value, float a_most) { return a_value > 1.0f ? static_cast<std::uint32_t>(std::min(a_value, a_most)) : 1u; };
			constexpr float kRangeSteps = 24.0f, kPowerSteps = 8.0f;
			a_flags |= kInstanceWater | pack(depth, 65535.0f) << kWaterDepthShift | pack(range / std::max(depth, 1.0f) * kRangeSteps + 0.5f, 31.0f) << kWaterRangeShift |
			           pack(power * kPowerSteps + 0.5f, 31.0f) << kWaterPowerShift;
			return true;
		}
		// Of the others only this shader has a lit, solid surface: grass, sky and effects have their own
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
			a_flags |= SnowOf(static_cast<const RE::BSLightingShaderProperty&>(*property));
		return true;
	}

	// Effects that give light of their own, of any size: those that add to the picture, and flames. What the game or the
	// weather lights, such as smoke and clouds, does not
	bool SceneTracker::AddsLight(const RE::BSGeometry& a_geometry)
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
		if (property->GetRTTI() != globals::rtti::BSEffectShaderPropertyRTTI.get() || !property->material || property->alpha < kMinAlpha)
			return false;
		if (property->flags.any(Flag::kDecal, Flag::kDynamicDecal, Flag::kRefraction, Flag::kTempRefraction, Flag::kEffectLighting))
			return false;
		const auto* alpha = runtime.alphaProperty.get();
		if (!alpha || !alpha->GetAlphaBlending())
			return true;
		// Others only tint what is behind them
		const auto source = alpha->GetSrcBlendMode(), behind = alpha->GetDestBlendMode();
		// Those that hide what is behind them give light if they are brighter than their texture, as flames are and dust
		// or spray is not, and do not take their color from the weather. The thin ones give next to nothing
		if (behind == Blend::kInvSrcAlpha) {
			const auto* material = static_cast<const RE::BSEffectShaderMaterial*>(property->material);
			if (property->flags.any(Flag::kExternalEmittance) || material->baseColorScale <= 1.0f || property->alpha * material->baseColor.alpha < kMinOpacity)
				return false;
		}
		return (source == Blend::kOne || source == Blend::kSrcAlpha) && (behind == Blend::kOne || behind == Blend::kInvSrcAlpha);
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
		// An animated one must not be baked every frame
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
		// The planes take its light from the billboard's own mesh
		if (PlanesOf(a_geometry) && !IsParticles(a_geometry))
			material.key ^= std::rotl(reinterpret_cast<std::uintptr_t>(runtime.rendererData) * 0x9E3779B97F4A7C15ull, 17) & ~0x1FFFFFFull;
		material.key |= static_cast<std::uint64_t>(material.paletteRow * kPaletteRows) << 15 | static_cast<std::uint64_t>(material.paletteAlphaRow * kPaletteRows) << 21;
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
			float until;  // The area of all up to and with this one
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
			// Spread evenly over a triangle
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

	SceneTracker::Material SceneTracker::ReadMaterial(RE::BSGeometry& a_geometry)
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
		// Animated trees are drawn with them whatever the flag says
		material.vertexColors = property->flags.any(Flag::kVertexColors, Flag::kTreeAnim);
		// On trees it says how far the wind moves them
		material.vertexAlpha = property->flags.any(Flag::kVertexAlpha) && property->flags.none(Flag::kTreeAnim);
		if (const auto* alpha = a_geometry.GetGeometryRuntimeData().alphaProperty.get(); alpha && alpha->GetAlphaTesting()) {
			material.alphaTested = true;
			material.alphaThreshold = alpha->alphaThreshold;
		}
		const auto add = [&](const RE::NiPointer<RE::NiSourceTexture>& a_texture) {
			if (material.textureCount < material.textures.size())
				material.textures[material.textureCount++] = a_texture;
		};
		const auto feature = base->GetFeature();
		if (feature == Feature::kMultiTexLand || feature == Feature::kMultiTexLandLODBlend) {
			material.landscape = true;
			material.vertexColors = !globals::features::lodBlending.settings.DisableTerrainVertexColors;
			static const REL::Relocation<std::uintptr_t> vanilla{ RE::BSLightingShaderMaterialLandscape::VTABLE[0] };
			if (*reinterpret_cast<const std::uintptr_t*>(base) == vanilla.address()) {
				const auto* land = static_cast<RE::BSLightingShaderMaterialLandscape*>(base);
				add(base->diffuseTexture);
				// The count is of the layers above the first
				const auto layers = std::min<std::size_t>(land->numLandscapeTextures, std::size(land->landscapeDiffuseTexture));
				for (std::size_t i = 0; i < layers; ++i)
					add(land->landscapeDiffuseTexture[i]);
			} else if (const auto* physical = dynamic_cast<BSLightingShaderMaterialPBRLandscape*>(base)) {
				for (const auto& texture : physical->landscapeBaseColorTextures) {
					if (material.textureCount < physical->numLandscapeTextures)
						add(texture);
				}
			}
		} else {
			add(base->diffuseTexture);
			if (feature == Feature::kGlowMap) {
				static const REL::Relocation<std::uintptr_t> vanilla{ RE::BSLightingShaderMaterialGlowmap::VTABLE[0] };
				if (*reinterpret_cast<const std::uintptr_t*>(base) == vanilla.address()) {
					add(static_cast<RE::BSLightingShaderMaterialGlowmap*>(base)->glowTexture);
					material.glowMap = true;
				}
			} else if (IsPhysical(*property)) {
				if (const auto* physical = dynamic_cast<BSLightingShaderMaterialPBR*>(base); physical && physical->emissiveTexture) {
					add(physical->emissiveTexture);
					material.glowMap = true;
				}
			}
		}
		material.key = static_cast<std::uint64_t>(material.vertexColors) | static_cast<std::uint64_t>(material.vertexAlpha) << 1 |
		               static_cast<std::uint64_t>(material.alphaTested) << 2 | static_cast<std::uint64_t>(material.alphaThreshold) << 3 |
		               static_cast<std::uint64_t>(material.landscape) << 11 | static_cast<std::uint64_t>(material.glowMap) << 12;
		for (std::uint32_t i = 0; i < material.textureCount; ++i)
			material.key = std::rotl((material.key ^ reinterpret_cast<std::uintptr_t>(material.textures[i].get())) * 0x9E3779B97F4A7C15ull, 29);
		return material;
	}

	float3 SceneTracker::ReadGlow(const RE::BSGeometry& a_geometry)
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
		const float scale = property->emissiveMult * (linearLighting.IsLinearLightingActive() ? linearLighting.settings.emitColorMult : 1.0f);
		return valid({ color.red * scale, color.green * scale, color.blue * scale });
	}

	std::uint32_t SceneTracker::PlaceGlow(Instance& a_instance, std::uint32_t a_flags)
	{
		if (a_flags & kInstanceWater)
			return a_flags;
		const auto* property = a_instance.geometry->GetGeometryRuntimeData().shaderProperty.get();
		const bool physical = !a_instance.material.effect && IsPhysical(*property);
		if (!a_instance.glow) {
			// What the weather lights may be dark now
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
				// The first place is dark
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

	// The game changes them with the weather, the time of day and by animation. No tree holds them
	void SceneTracker::UpdateGlows()
	{
		bool changed = !glowBuffer || glowColors.size() != glowing.size();
		glowColors.resize(glowing.size());
		for (std::size_t i = 0; i < glowing.size(); ++i) {
			float4 now{};
			if (const auto* geometry = glowing[i]) {
				const auto glow = ReadGlow(*geometry);
				const auto& instance = instances[instanceOf.at(geometry)];
				const auto& particles = instance.particles;
				// How much of the planes is filled scales light, not the colour that stands for it
				const float filled = ToScene(float3(particles.w)).x;
				now = { glow.x * particles.x * filled, glow.y * particles.y * filled, glow.z * particles.z * filled, instance.colors && instance.colors->glow ? static_cast<float>(instance.colors->count) : 0.0f };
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
		const bool effect = AddsLight(a_geometry);
		if (!effect && !Accepts(a_geometry, flags)) {
			if (it != instanceOf.end())
				Remove(it->second);
			return;
		}
		const auto planes = effect ? PlanesOf(a_geometry) : 0;
		auto* renderer = planes ? PlaneShape(planes) : RendererOf(a_geometry);
		auto material = effect ? ReadEffect(a_geometry) : ReadMaterial(a_geometry);
		if (it != instanceOf.end()) {
			auto& known = instances[it->second];
			known.walk = walkIndex;
			if (known.renderer == renderer && known.material.key == material.key) {
				flags = PlaceGlow(known, flags);
				if (known.flags != flags) {
					known.flags = flags;
					topLevelDirty = true;
					stillDirty = stillDirty || known.still;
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
		instance.material = std::move(material);
		instance.skeleton.reset(SkeletonOf(a_geometry));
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
		instance.movingUntil = frame + kMovingFrames;
		instance.usable = (renderer->rawVertexData && renderer->rawIndexData) || (renderer->vertexBuffer && renderer->indexBuffer);
		if (!instance.usable)
			++statistics.unreadable;
		++rendererUses[renderer];
		instanceOf[&a_geometry] = instances.size();
		waiting.push_back(instances.size());
		instances.push_back(std::move(instance));
	}

	void SceneTracker::ReleaseData(Instance& a_instance)
	{
		if (a_instance.colors && --a_instance.colors->users == 0) {
			colorPool->Free(a_instance.colors->first - a_instance.colors->coverage, a_instance.colors->coverage + a_instance.colors->count + a_instance.colors->glow);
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
		topLevelDirty = topLevelDirty || instance.colors;
		stillDirty = stillDirty || instance.still;
		ReleaseData(instance);
		if (instance.glow) {
			glowing[instance.glow] = nullptr;
			freeGlows.push_back(instance.glow);
		}
		Retire(instance);
		// The address may come to hold another mesh once nothing keeps this one
		if (const auto uses = rendererUses.find(instance.renderer); uses != rendererUses.end() && --uses->second == 0) {
			rendererUses.erase(uses);
			meshOf.erase(instance.renderer);
		}
		instanceOf.erase(instance.geometry.get());
		if (const auto last = instances.size() - 1; a_index != last) {
			instances[a_index] = std::move(instances[last]);
			instanceOf[instances[a_index].geometry.get()] = a_index;
		}
		instances.pop_back();
		waitingDirty = true;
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
			a_instance.movingUntil = frame + kMovingFrames;
			topLevelDirty = topLevelDirty || a_instance.colors;
			stillDirty = stillDirty || a_instance.still;
			a_instance.still = false;
		};
		std::uint32_t moving = 0;
		for (auto& instance : instances) {
			if (instance.movingUntil > frame) {
				++moving;
				read(instance);
			} else if (!instance.still) {
				instance.still = true;
				stillDirty = true;
				topLevelDirty = true;
			}
		}
		const auto count = instances.size();
		for (std::size_t i = 0; i < (count + kTransformShare - 1) / kTransformShare; ++i) {
			auto& instance = instances[transformCursor++ % count];
			if (instance.movingUntil <= frame)
				read(instance);
		}
		statistics.moving = moving;
	}

	// Where a system's particles are and what light they add up to. Flames flicker: the planes stay where they are until
	// the particles have clearly left them, as moving them builds the tree again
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
				// Those that stay behind when the system moves are still kept in units of its scale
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
			// None now: where some may come is not known, so what there is stays, dark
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
			topLevelDirty = topLevelDirty || a_instance.colors;
			stillDirty = stillDirty || a_instance.still;
		}
		// The planes' light over all directions is that of the particles, which face whoever looks
		constexpr float kFollow = 0.25f;
		float filled = kQuadArea * area / (PlanesSeen(a_instance.planes) * world.scale * world.scale);
		// Those that also hide what is behind them do not add up without end
		if (const auto* alpha = system->GetGeometryRuntimeData().alphaProperty.get(); alpha && alpha->GetDestBlendMode() == RE::NiAlphaProperty::AlphaFunction::kInvSrcAlpha)
			filled = std::min(filled, 1.0f);
		const float4 now(color.x, color.y, color.z, filled);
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
			topLevelDirty = topLevelDirty || a_instance.colors;
			stillDirty = stillDirty || a_instance.still;
		}
		// The planes' light over all directions is that of the mesh, whose layers add up
		constexpr float kMostLayers = 4.0f;
		const float scale = a_instance.geometry->world.scale;
		const float area = a_instance.material.shape ? a_instance.material.shape->area * scale * scale / (world.scale * world.scale) : kQuadArea;
		a_instance.particles.w = std::min(area, kMostLayers * kQuadArea) / PlanesSeen(a_instance.planes);
	}

	void SceneTracker::RequestMesh(Instance& a_instance)
	{
		meshOf[a_instance.renderer] = 0;
		++pendingMeshes;
		MeshSource source;
		std::memcpy(&source.descriptor, &a_instance.renderer->vertexDesc, sizeof(source.descriptor));
		source.vertices = a_instance.renderer->rawVertexData;
		source.indices = a_instance.renderer->rawIndexData;
		// The geometry travels with the job and back: its data outlives the job, and it is let go on this thread
		auto result = std::make_shared<MeshResult>();
		result->renderer = a_instance.renderer;
		result->geometry = a_instance.geometry;
		result->generation = generation;

		if (const auto* skin = a_instance.geometry->GetGeometryRuntimeData().skinInstance.get()) {
			// Its triangles are split in groups of a few bones each, that share the vertices
			const auto& partition = *skin->skinPartition;
			auto triangles = std::make_shared<std::vector<std::uint8_t>>();
			for (std::uint32_t i = 0; i < partition.numPartitions; ++i) {
				const auto& group = partition.partitions[i];
				if (!group.buffData || !group.buffData->rawIndexData)
					continue;
				const auto* first = reinterpret_cast<const std::uint8_t*>(group.buffData->rawIndexData);
				triangles->insert(triangles->end(), first, first + static_cast<std::size_t>(group.triangles) * 3 * sizeof(std::uint16_t));
				source.triangleCount += group.triangles;
			}
			source.vertexCount = partition.vertexCount;
			source.indices = reinterpret_cast<const std::uint16_t*>(triangles->data());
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

		// The landscape's vertices are only on the GPU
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
			const auto start = Now();
			a_result->hash = a_source.ContentHash() | 1;
			a_result->data = BuildMesh(a_source);
			a_result->milliseconds = static_cast<float>(MillisecondsSince(start));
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
			const bool current = result.generation == generation;
			if (current)
				--pendingMeshes;
			if (!result.data)
				continue;
			if (!meshes.contains(result.hash)) {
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
				mesh->uvDensity = data.uvDensity;
				mesh->unusedSince = frame;
				nodePool->Upload(mesh->firstNode, data.nodes.data(), mesh->nodeCount);
				trianglePool->Upload(mesh->firstTriangle, data.triangles.data(), mesh->triangleCount);
				vertexPool->Upload(mesh->firstVertex, data.vertices.data(), mesh->vertexCount);
				uploaded += data.nodes.size() * sizeof(BvhNode) + data.triangles.size() * sizeof(BvhTriangle) + data.vertices.size() * sizeof(BakeVertex);
				meshes[result.hash] = std::move(mesh);
			}
			if (current && rendererUses.contains(result.renderer))
				meshOf[result.renderer] = result.hash;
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
			const auto known = meshOf.find(instance.renderer);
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
				entry->count = instance.mesh->vertexCount;
				entry->coverage = instance.material.alphaTested ? instance.mesh->triangleCount : 0;
				entry->glow = instance.material.glowMap ? entry->count : 0;
				std::vector<std::uint32_t> unbaked(entry->coverage + entry->count, instance.material.color);
				unbaked.resize(unbaked.size() + entry->glow, 0);
				if (instance.flags & kInstanceWater)
					unbaked[1] = instance.material.shallow;
				const auto place = colorPool->Allocate(static_cast<std::uint32_t>(unbaked.size()));
				colorPool->Upload(place, unbaked.data(), static_cast<std::uint32_t>(unbaked.size()));
				entry->first = place + entry->coverage;
			}
			++entry->users;
			instance.colors = entry.get();
			topLevelDirty = true;
			stillDirty = stillDirty || instance.still;
			return true;
		});
	}

	void SceneTracker::Bake(const BakeShaders& a_shaders, ID3D11SamplerState* a_sampler)
	{
		if (!a_shaders.colors || !a_shaders.landscape || !a_shaders.coverage)
			return;
		auto* context = globals::d3d::context;
		std::uint32_t baked = 0, pending = 0;
		for (auto& instance : instances) {
			if (!instance.colors || instance.colors->baked || !instance.material.textureCount)
				continue;
			// Textures arrive after the mesh that uses them
			std::array<ID3D11ShaderResourceView*, 6> textures{};
			bool ready = true;
			for (std::uint32_t i = 0; i < instance.material.textureCount; ++i) {
				const auto* texture = instance.material.textures[i].get();
				if (texture && texture->rendererTexture)
					textures[i] = REX::W32::AsReal(texture->rendererTexture->resourceView);
				ready = ready && (textures[i] || !texture);
			}
			if (!ready) {
				// A texture that never comes must not hold the place unsettled
				auto& since = instance.colors->missedSince;
				if (!since)
					since = Now();
				if (MillisecondsSince(since) < kTexturePatienceMs)
					++pending;
				continue;
			}
			if (baked >= kBakesPerFrame) {
				++pending;
				continue;
			}
			if (!baked) {
				ID3D11UnorderedAccessView* output = colorPool->UAV();
				ID3D11ShaderResourceView* vertices = vertexPool->SRV();
				ID3D11ShaderResourceView* triangles = trianglePool->SRV();
				ID3D11Buffer* constants = bakeConstants->CB();
				context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
				context->CSSetShaderResources(0, 1, &vertices);
				context->CSSetShaderResources(7, 1, &triangles);
				context->CSSetConstantBuffers(0, 1, &constants);
				context->CSSetSamplers(0, 1, &a_sampler);
			}
			const auto count = instance.colors->count;
			context->CSSetShader(instance.material.landscape ? a_shaders.landscape : a_shaders.colors, nullptr, 0);
			bakeConstants->Update(BakeConstants{ instance.mesh->firstVertex, instance.colors->first, count, instance.material.textureCount,
				instance.material.vertexColors, instance.material.vertexAlpha, instance.mesh->uvDensity, instance.material.alphaTested,
				instance.mesh->firstTriangle, instance.colors->coverage, instance.material.alphaThreshold / 255.0f, instance.colors->glow ? instance.colors->first + count : 0,
				instance.material.effect, instance.material.textureAlpha, instance.material.paletteColor, instance.material.paletteAlpha, instance.material.paletteRow, instance.material.paletteAlphaRow,
				instance.material.shape ? BillboardShape::kPoints : 0, 0,
				instance.material.shape ? instance.material.shape->places : decltype(BillboardShape::places){}, instance.material.shape ? instance.material.shape->tints : decltype(BillboardShape::tints){} });
			context->CSSetShaderResources(1, static_cast<UINT>(textures.size()), textures.data());
			constexpr std::uint32_t kGroupSize = 64;
			context->Dispatch((count + kGroupSize - 1) / kGroupSize, 1, 1);
			if (instance.colors->coverage) {
				context->CSSetShader(a_shaders.coverage, nullptr, 0);
				context->Dispatch((instance.colors->coverage + kGroupSize - 1) / kGroupSize, 1, 1);
			}
			instance.colors->baked = true;
			++baked;
		}
		statistics.pendingBakes = pending;
		if (baked) {
			ID3D11UnorderedAccessView* output = nullptr;
			std::array<ID3D11ShaderResourceView*, 8> views{};
			ID3D11Buffer* constants = nullptr;
			context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
			context->CSSetShaderResources(0, static_cast<UINT>(views.size()), views.data());
			context->CSSetConstantBuffers(0, 1, &constants);
			context->CSSetShader(nullptr, nullptr, 0);
		}
	}

	void SceneTracker::ReceiveTopLevel()
	{
		std::unique_ptr<TopLevel> top;
		{
			std::lock_guard lock(resultMutex);
			top = std::move(topLevelResult);
		}
		if (!top)
			return;
		topLevelBuilding = false;
		if (top->generation != generation)
			return;
		UploadDynamic(topLevelNodes, topLevelNodeCapacity, top->nodes.data(), top->nodes.size(), sizeof(BvhNode), "RTGI::TopLevelNodes");
		UploadDynamic(topLevelInstances, topLevelInstanceCapacity, top->instances.data(), top->instances.size(), sizeof(BvhInstance), "RTGI::Instances");
		statistics.placed = static_cast<std::uint32_t>(top->instances.size());
		++statistics.topLevelBuilds;
		statistics.topLevelMs = std::lerp(statistics.topLevelMs, top->milliseconds, 0.05f);
		settled = settled || top->complete;
	}

	void SceneTracker::RequestTopLevel()
	{
		const bool complete = AllBuilt();
		if (topLevelBuilding || (!topLevelDirty && (settled || !complete)))
			return;
		topLevelDirty = false;
		topLevelBuilding = true;

		struct Placement
		{
			RE::NiTransform world;
			Bounds bounds;
			std::uint32_t firstNode, firstTriangle, firstColor, flags;
		};
		struct Placements
		{
			std::vector<Placement> still, moving;
			bool stillChanged;
		};
		auto placements = std::make_shared<Placements>();
		placements->stillChanged = std::exchange(stillDirty, false);
		if (placements->stillChanged)
			placements->still.reserve(instances.size());
		for (const auto& instance : instances) {
			if (instance.colors && Placed(instance.world) && (placements->stillChanged || !instance.still))
				(instance.still ? placements->still : placements->moving).push_back({ instance.world, instance.mesh->bounds, instance.mesh->firstNode, instance.mesh->firstTriangle, instance.colors->first, instance.flags });
		}
		workers->Push([this, placements, complete, built = generation] {
			const auto start = Now();
			const auto build = [](std::span<const Placement> a_placements) {
				// Two trees share the places. A tree over instances has fewer nodes than those
				a_placements = a_placements.first(std::min<std::size_t>(a_placements.size(), BvhNode::kMostPlaces / 2 - 1));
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
						// A flat box would be missed through rounding: positions far from the origin are coarse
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
					instance.firstColor = placement.firstColor;
					instance.flags = placement.flags;
				}
				InstanceTree tree;
				std::vector<std::uint32_t> order;
				tree.nodes = BuildInstanceBvh(bounds, order);
				tree.instances.reserve(placed.size());
				for (const auto index : order)
					tree.instances.push_back(placed[index]);
				return tree;
			};
			if (placements->stillChanged)
				stillTree = build(placements->still);
			const auto moving = build(placements->moving);
			auto top = std::make_unique<TopLevel>();
			top->generation = built;
			top->complete = complete;
			top->nodes = JoinBvhs(stillTree.nodes, static_cast<std::uint32_t>(stillTree.instances.size()), moving.nodes);
			top->instances.reserve(stillTree.instances.size() + moving.instances.size());
			top->instances.insert(top->instances.end(), stillTree.instances.begin(), stillTree.instances.end());
			top->instances.insert(top->instances.end(), moving.instances.begin(), moving.instances.end());
			top->milliseconds = static_cast<float>(MillisecondsSince(start));
			std::lock_guard lock(resultMutex);
			topLevelResult = std::move(top);
		});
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
			std::erase_if(meshOf, [&](const auto& a_entry) { return a_entry.second == mesh.hash; });
			it = meshes.erase(it);
		}
	}
}
