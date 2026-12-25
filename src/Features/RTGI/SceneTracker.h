#pragma once

#include "SceneBvh.h"

#include <unordered_map>

namespace RTGIScene
{
	/**
	 * @brief Mirrors the loaded world as a two level hierarchy for ray tracing.
	 *
	 * Attach and detach hooks report what the engine adds to and takes from the scene graph, so a new subtree is read
	 * the next frame. A walk of the whole graph runs alongside, a little a frame, and corrects what no hook reports
	 * (visibility flags, swapped materials). Transforms of moving objects are read every frame, the others in turn.
	 * Meshes are decoded and built on worker threads; the top level is rebuilt there too and swapped in when done.
	 */
	class SceneTracker
	{
	public:
		struct Statistics
		{
			std::uint32_t instances = 0;
			std::uint32_t placed = 0;  ///< Instances in the current top level
			std::uint32_t moving = 0;
			std::uint32_t glowing = 0;
			std::uint32_t meshes = 0;
			std::uint32_t triangles = 0;  ///< Of the unique meshes
			std::uint32_t pendingMeshes = 0;
			std::uint32_t pendingBakes = 0;
			std::uint32_t walkFrames = 0;  ///< Frames the last whole walk took
			std::uint32_t topLevelBuilds = 0;
			std::uint32_t readBack = 0;    ///< Meshes copied from the GPU, for want of a CPU copy
			std::uint32_t unreadable = 0;  ///< Objects without any vertices to read
			std::uint32_t corrected = 0;   ///< Instances the walk found that no hook had reported
			std::uint64_t bytes = 0;
			float cpuMs = 0.0f;
			float cpuPeakMs = 0.0f;
			float topLevelMs = 0.0f;  ///< In the background, for each top level
			float meshMs = 0.0f;      ///< In the background, for all meshes so far
		};

		struct BakeShaders
		{
			ID3D11ComputeShader* colors;
			ID3D11ComputeShader* landscape;
			ID3D11ComputeShader* coverage;
		};

		/** @brief Hooks scene graph changes. Call once, after the plugin loads. */
		static void InstallHooks();

		SceneTracker();
		~SceneTracker();

		/** @brief Follows the scene for one frame, and uploads what became ready. Render thread. */
		void Update(const BakeShaders& a_shaders, ID3D11SamplerState* a_sampler);
		/**
		 * @brief Lets go of the objects no longer followed. Call once a frame is presented: the draws of a frame refer
		 * to objects without keeping them, so none may be destroyed under way.
		 */
		void EndFrame(bool a_loading);
		/** @brief Bakes all colours again, as when the colour pipeline changes. */
		void ForgetColors();
		/** @brief Forgets the scene, as when a save loads. */
		void Reset();
		/** @brief Whether the scene has changed place, so what is lit from it must start again. Clears the flag. */
		bool TakeDiscontinuity() { return std::exchange(discontinuity, false); }
		/** @brief Whether all that the scene held when it last changed place can be traced. */
		bool Settled() const { return settled; }

		bool Ready() const { return topLevelNodes && statistics.placed; }
		/** @brief Top level nodes, instances, nodes, triangles, colours, glow colours. */
		std::array<ID3D11ShaderResourceView*, 6> Views() const;
		const Statistics& GetStatistics() const { return statistics; }

	private:
		struct Mesh
		{
			std::uint64_t hash = 0;
			std::uint32_t firstNode = 0, nodeCount = 0;
			std::uint32_t firstTriangle = 0, triangleCount = 0;
			std::uint32_t firstVertex = 0, vertexCount = 0;
			Bounds bounds;
			float uvDensity = 1.0f;
			std::uint32_t users = 0;
			std::uint64_t unusedSince = 0;
		};

		/** @brief A mesh's vertex colours under one material, after what an alpha test leaves of its triangles. */
		struct Colors
		{
			std::uint32_t first = 0, count = 0;
			std::uint32_t coverage = 0;  ///< Entries before the first
			std::uint32_t glow = 0;      ///< Entries after the last, of the glow map
			std::uint32_t users = 0;
			std::int64_t missedSince = 0;  ///< When its textures were first not there
			bool baked = false;
		};

		/** @brief What the planes that stand for a billboard take from its own mesh: points spread evenly over its surface. */
		struct BillboardShape
		{
			static constexpr std::uint32_t kPoints = 16;
			float area = 0.0f;                     ///< As seen from the side that shows most of it, in its own units
			std::array<float4, kPoints> places{};  ///< In the texture. z: how much of it a point stands for, along one side
			std::array<float4, kPoints> tints{};   ///< The vertex colour
		};

		/** @brief The textures an instance's colours are baked from. */
		struct Material
		{
			std::shared_ptr<const BillboardShape> shape;  ///< Null where no mesh of its own can be read
			std::array<RE::NiPointer<RE::NiSourceTexture>, 6> textures;
			std::uint32_t textureCount = 0;
			bool landscape = false;  ///< Vertex colours tint it, but do not darken it
			bool vertexColors = false;
			bool vertexAlpha = false;
			bool alphaTested = false;
			bool glowMap = false;  ///< The last of the textures
			bool effect = false;   ///< It only adds light. What follows is for those alone
			bool textureAlpha = false;
			bool paletteColor = false;  ///< The last of the textures is the palette
			bool paletteAlpha = false;
			float paletteRow = 1.0f;
			float paletteAlphaRow = 1.0f;
			std::uint32_t color = 0xFF606060u;    ///< Until it is baked, and for good without textures
			std::uint32_t shallow = 0xFF606060u;  ///< Of water, whose colour is that where it is deep
			std::uint8_t alphaThreshold = 0;
			std::uint64_t key = 0;
		};

		struct Instance
		{
			RE::NiPointer<RE::BSGeometry> geometry;
			RE::NiPointer<RE::NiAVObject> skeleton;  ///< Of a skinned mesh
			RE::BSGraphics::TriShape* renderer = nullptr;
			Material material;
			RE::NiTransform world;
			std::uint32_t flags = 0;
			std::uint32_t glow = 0;                      ///< Its place among the glow colours, 0 if it has none
			std::uint32_t planes = 0;                    ///< How many crossed planes stand for it, 0 if its own mesh does
			float4 particles{ 1.0f, 1.0f, 1.0f, 1.0f };  ///< Scales the light of an effect: the colour of its particles, and the share of its planes they fill
			Mesh* mesh = nullptr;
			Colors* colors = nullptr;
			std::uint64_t walk = 0;         ///< The walk that last saw it
			std::uint64_t movingUntil = 0;  ///< Its transform is read every frame until then
			bool usable = true;
			bool still = false;  ///< Kept in the tree of what stands still
		};

		struct MeshResult
		{
			RE::BSGraphics::TriShape* renderer = nullptr;
			RE::NiPointer<RE::BSGeometry> geometry;
			std::unique_ptr<MeshData> data;
			std::uint64_t hash = 0;
			std::uint64_t generation = 0;
			float milliseconds = 0.0f;
		};

		struct TopLevel
		{
			float milliseconds = 0.0f;
			std::vector<BvhNode> nodes;
			std::vector<BvhInstance> instances;
			std::uint64_t generation = 0;
			bool complete = false;  ///< Nothing seen was left to be built when it was asked for
		};

		/** @brief A mesh on its way back from the GPU. */
		struct Readback
		{
			std::shared_ptr<MeshResult> result;
			MeshSource source;
			winrt::com_ptr<ID3D11Buffer> vertices, indices;
			std::uint64_t readyAt = 0;
		};

		void DrainEvents();
		void Walk();
		void VisitObject(const RE::NiPointer<RE::NiAVObject>& a_visit, std::vector<RE::NiPointer<RE::NiAVObject>>& a_stack, bool a_reported);
		void VisitGeometry(RE::BSGeometry& a_geometry, bool a_reported);
		static bool Accepts(RE::BSGeometry& a_geometry, std::uint32_t& a_flags);
		static bool AddsLight(const RE::BSGeometry& a_geometry);
		static Material ReadEffect(const RE::BSGeometry& a_geometry);
		static std::shared_ptr<const BillboardShape> ReadShape(RE::BSGeometry& a_geometry);
		void ReadParticles(Instance& a_instance);
		void ReadBillboard(Instance& a_instance);
		static Material ReadMaterial(RE::BSGeometry& a_geometry);
		/** @brief The light a geometry gives of its own now. */
		static float3 ReadGlow(const RE::BSGeometry& a_geometry);
		/** @brief The flags of an instance with its place among the glow colours, which it gets here if it glows. */
		std::uint32_t PlaceGlow(Instance& a_instance, std::uint32_t a_flags);
		void UpdateGlows();
		void Remove(std::size_t a_index);
		void Retire(RE::NiPointer<RE::NiRefObject> a_object);
		void Retire(Instance& a_instance);
		void ReleaseData(Instance& a_instance);
		void UpdateTransforms();
		void RequestMesh(Instance& a_instance);
		void PushBuild(const MeshSource& a_source, std::shared_ptr<MeshResult> a_result, std::shared_ptr<std::vector<std::uint8_t>> a_storage);
		void ReceiveReadbacks();
		bool AllBuilt() const;
		void ReceiveMeshes();
		void AssignData();
		void Bake(const BakeShaders& a_shaders, ID3D11SamplerState* a_sampler);
		void ReceiveTopLevel();
		void RequestTopLevel();
		void EvictUnused();
		void PushRoots();

		std::vector<Instance> instances;
		std::unordered_map<const RE::BSGeometry*, std::size_t> instanceOf;
		std::unordered_map<std::uint64_t, std::unique_ptr<Mesh>> meshes;            ///< By content
		std::unordered_map<const RE::BSGraphics::TriShape*, std::uint64_t> meshOf;  ///< 0 while it is built, or has nothing usable
		std::unordered_map<const RE::BSGraphics::TriShape*, std::uint32_t> rendererUses;
		std::map<std::pair<std::uint64_t, std::uint64_t>, std::unique_ptr<Colors>> colors;  ///< By mesh and material
		std::vector<std::size_t> waiting;                                                   ///< Instances that may lack a mesh or colours
		bool waitingDirty = false;

		std::vector<RE::NiPointer<RE::NiRefObject>> retired;  ///< Kept until the frame ends
		bool updated = false;                                 ///< This frame
		std::vector<RE::NiPointer<RE::NiAVObject>> walkStack;
		std::uint64_t walkIndex = 1;
		std::uint64_t resetWalk = 1;  ///< The walk under way when the scene was last forgotten
		std::uint32_t walkFrame = 0;
		std::uint32_t urgentFrames = 0;
		std::size_t transformCursor = 0;
		std::uint64_t frame = 0;
		std::uint64_t generation = 1;
		bool discontinuity = true;
		bool settled = false;
		const void* currentPlace = nullptr;

		/** @brief A tree over instances, which are in the order of its leaves. */
		struct InstanceTree
		{
			std::vector<BvhNode> nodes;
			std::vector<BvhInstance> instances;
		};
		InstanceTree stillTree;  ///< Belongs to the job that builds the top level
		bool stillDirty = true;
		bool topLevelDirty = false;
		bool topLevelBuilding = false;
		std::mutex resultMutex;
		std::deque<MeshResult> meshResults;
		std::unique_ptr<TopLevel> topLevelResult;
		std::uint32_t pendingMeshes = 0;
		std::deque<Readback> readbacks;

		std::vector<const RE::BSGeometry*> glowing{ nullptr };  ///< By place among the glow colours. The first belongs to none
		std::vector<std::uint32_t> freeGlows;
		std::vector<float4> glowColors;
		std::unique_ptr<Buffer> glowBuffer;
		std::uint32_t glowCapacity = 0;

		std::unique_ptr<BufferPool> nodePool, trianglePool, vertexPool, colorPool;
		std::unique_ptr<Buffer> topLevelNodes, topLevelInstances;
		std::uint32_t topLevelNodeCapacity = 0, topLevelInstanceCapacity = 0;
		std::unique_ptr<ConstantBuffer> bakeConstants;
		Statistics statistics;
		std::unique_ptr<Workers> workers;  ///< Last: its threads end before what they write to goes
	};
}
