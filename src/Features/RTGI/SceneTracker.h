#pragma once

#include "SceneBvh.h"

#include <chrono>
#include <unordered_map>

namespace RTGIScene
{
	/**
	 * @brief Maintains a two level BVH of the loaded world for ray tracing.
	 *
	 * Hooks report objects attached to and detached from the scene graph, which are processed in the next frame. An
	 * incremental walk of the whole graph finds changes without a hook, such as visibility flags and swapped materials.
	 * Transforms of moving objects are read every frame, those of still objects every few frames.
	 *
	 * The instances are in three trees. Worker threads build the meshes and the tree of what is still, which is swapped in
	 * when finished. Scenery that moves, such as doors, mill wheels and banners, has a small tree that is built again
	 * whenever the probes trace something. Both are joined under one root and make up the scene of the probes. Characters
	 * and loose objects are not in it: they move faster than the probes' light follows. They have a tree of their own, built
	 * every frame, and a second root joins all three for the rays of reflections.
	 */
	class SceneTracker
	{
	public:
		struct Statistics
		{
			std::uint32_t instances = 0;
			std::uint32_t placed = 0;  ///< Instances in the still tree
			std::uint32_t moving = 0;  ///< Instances in the moving tree
			std::uint32_t loose = 0;   ///< Instances in the loose tree
			std::uint32_t glowing = 0;
			std::uint32_t meshes = 0;
			std::uint32_t triangles = 0;  ///< In the triangle buffer: of unique meshes, and of the copy of each posed one
			std::uint32_t pendingMeshes = 0;
			std::uint32_t pendingBakes = 0;
			std::uint32_t bakes = 0;       ///< Since the game started
			std::uint32_t walkFrames = 0;  ///< Frames that the last full walk took
			std::uint32_t stillBuilds = 0;
			std::uint32_t unreadable = 0;  ///< Objects without readable vertices
			std::uint32_t corrected = 0;   ///< Instances found by the walk that no hook reported
			std::uint64_t bytes = 0;       ///< Of the pools for meshes
			float cpuMs = 0.0f;
			float cpuPeakMs = 0.0f;
			std::uint32_t posedMeshes = 0;  ///< In the last frames that posed them
			float movingMs = 0.0f;          ///< Time per frame to build the moving and the loose tree
			float stillMs = 0.0f;           ///< Worker time per build of the still tree
			float meshMs = 0.0f;            ///< Total worker time for meshes
		};

		struct BakeShaders
		{
			ID3D11ComputeShader* objects;
			ID3D11ComputeShader* landscape;
		};

		struct PoseShaders
		{
			ID3D11ComputeShader* triangles;
			ID3D11ComputeShader* nodes;
		};

		/** @brief Hooks scene graph changes. Call once, after the plugin loads. */
		static void InstallHooks();

		SceneTracker();
		~SceneTracker();

		/** @brief Updates the scene and uploads finished meshes. Without a_loose, characters and loose objects are given up. Render thread, once per frame. */
		void Update(const BakeShaders& a_shaders, ID3D11SamplerState* a_sampler, bool a_loose);
		/**
		 * @brief Releases objects that are no longer tracked. Call after present: draws refer to objects without holding a
		 * reference, so releasing the last one during a frame would leave them dangling. Does nothing on other threads than
		 * the one of Update.
		 */
		void EndFrame();
		/** @brief Gives up the whole scene, so that a loading screen does not keep the old cell alive. Render thread. */
		void Leave();
		/** @brief Bakes all colours again. Call when the colour pipeline changes. */
		void ForgetColors();
		/** @brief Drops the whole scene. Call when a save loads. */
		void Reset();
		/** @brief Drops the scene and ignores its changes until the next Update. */
		void Stop();
		/** @brief Whether the scene was replaced or its colours were forgotten since the last call, so that the probes must restart. */
		bool TakeDiscontinuity() { return std::exchange(discontinuity, false); }
		/** @brief Whether the still tree contains everything that was loaded after the last scene change. */
		bool Settled() const { return settled; }

		/**
		 * @brief Builds the trees of moving scenery and of loose objects in the pose of this frame. Compute shaders pose the
		 * skinned meshes. Render thread, after Update.
		 */
		void Place(const float3& a_eye, const PoseShaders& a_shaders, bool a_scenery, bool a_loose);

		/** @brief Whether Place has to run for the scenery before anything is traced: the still tree has changed, or something that moved is gone, with the data that the moving tree refers to. */
		bool PlaceDue() const { return placeDue || (looseFilled && !followsLoose); }
		/** @brief The passes of Place, for the profiler. */
		static constexpr std::array kPosePasses{ "RTGI::PoseTriangles", "RTGI::RefitNodes" };
		/** @brief Whether the scene contained water when Place was last called. */
		bool HasWater() const { return hasWater; }

		bool Ready() const { return sceneNodes && statistics.placed; }
		/** @brief Top level nodes, instances, nodes, triangles, colours, glow colours. */
		std::array<ID3D11ShaderResourceView*, 6> Views() const;
		const Statistics& GetStatistics() const { return statistics; }
		/** @brief The rooms and portals of the cell that contain objects. Element i is room i + 1 of an instance. For comparison
		 *  only, not referenced. */
		std::span<const RE::NiNode* const> Rooms() const { return rooms; }

	private:
		struct Mesh
		{
			std::uint64_t hash = 0;
			std::uint32_t firstNode = 0, nodeCount = 0;
			std::uint32_t firstTriangle = 0, triangleCount = 0;
			std::uint32_t firstVertex = 0, vertexCount = 0;
			Bounds bounds;
			// Only for meshes posed by their bones
			std::uint32_t firstSkin = 0;
			std::vector<BoneBounds> bones;
			std::vector<std::uint32_t> levels;  ///< See MeshData
			float uvDensity = 1.0f;
			std::uint32_t users = 0;
			std::uint64_t unusedSince = 0;  ///< Frame in which it lost its last user
			std::uint64_t until = 0;        ///< Index of the first still tree without it, once unused
		};

		/** @brief What controllers have changed about a material's texture coordinates so far. */
		struct TextureMotion
		{
			std::optional<float4> seen;  ///< Scale and offset at the last visit
			bool scales = false, shifts = false;
		};

		/** @brief Samples and a glow slot of a removed object, which the traced still tree may refer to until it is replaced. */
		struct Released
		{
			std::uint64_t until = 0;  ///< Index of the first still tree without the object
			std::uint32_t firstSample = 0, sampleCount = 0;
			std::uint32_t glow = 0;  ///< 0 for none
		};

		/** @brief Samples spread evenly over a billboard's mesh, from which its crossed planes are baked. */
		struct BillboardShape
		{
			static constexpr std::uint32_t kPoints = 16;
			float area = 0.0f;                     ///< Largest projected area along an axis, in mesh units
			std::array<float4, kPoints> places{};  ///< xy: texture coordinate, z: side length of the texture area that a point covers
			std::array<float4, kPoints> tints{};   ///< Vertex colours
		};

		/** @brief Inputs of the colour bake. */
		struct Material
		{
			std::shared_ptr<const BillboardShape> shape;  ///< Only for billboards with a readable mesh
			static constexpr std::size_t kLayers = 6;
			std::array<RE::NiPointer<RE::NiSourceTexture>, 2 * kLayers> textures;  ///< Colours, then from kLayers the normal maps
			std::uint32_t textureCount = 0;
			bool landscape = false;  ///< Terrain, whose texture layers are blended. Vertex colours tint it without darkening it, except for True PBR
			bool vertexColors = false;
			bool vertexAlpha = false;
			bool alphaTested = false;
			bool modelNormals = false;         ///< The normal map is relative to the mesh
			bool physical = false;             ///< A True PBR material
			std::uint32_t linearTextures = 0;  ///< One bit per colour texture that stores linear colours
			bool glowMap = false;              ///< Stored as the last colour texture
			bool effect = false;               ///< Emissive effect. The next five members only apply to these
			bool textureAlpha = false;
			bool paletteColor = false;  ///< The last colour texture is the palette
			bool paletteAlpha = false;
			float paletteRow = 1.0f;
			float paletteAlphaRow = 1.0f;
			float4 uvTransform{ 1.0f, 1.0f, 0.0f, 0.0f };  ///< Scale and offset of the texture coordinates
			std::uint32_t color = 0xFF606060u;             ///< Used until the bake, or permanently without textures. Deep colour for water
			std::uint32_t shallow = 0xFF606060u;           ///< Shallow colour of water
			std::uint32_t tint = 0;                        ///< Of hair, skin or a face, with the kind in the top 8 bits
			float colorScale = 1.0f;                       ///< Base colour multiplier of Advanced Skin
			std::uint8_t alphaThreshold = 0;
			std::uint64_t key = 0;
		};

		/** @brief Baked samples of a mesh with one material: two elements per triangle, then one per triangle for a glow map. */
		struct Colors
		{
			std::uint32_t first = 0, count = 0;
			std::uint32_t glow = 0;  ///< Offset of the glow map's elements from first, 0 without one
			std::uint32_t users = 0;
			std::chrono::steady_clock::time_point missedSince{};  ///< Time at which its textures were first found missing
			bool baked = false;
			bool partial = false;                         ///< Baked without the textures that are still missing
			std::pair<std::uint64_t, std::uint64_t> key;  ///< In colors
			decltype(Material::textures) textures;        ///< Part of the key by their addresses, which no others may get
		};

		/** @brief A mesh, or an instance's posed copy of it, with its world transform. Input of BuildTree. */
		struct Placement
		{
			RE::NiTransform world;
			Bounds bounds;
			std::uint32_t firstNode, firstTriangle, firstSample, flags;
			std::uint8_t room = 0;
		};

		struct Instance
		{
			RE::NiPointer<RE::BSGeometry> geometry;
			RE::NiPointer<RE::NiAVObject> skeleton;        ///< Only for skinned meshes
			RE::NiPointer<RE::NiSkinPartition> partition;  ///< Only for skinned meshes. Owns the vertices
			RE::BSGraphics::TriShape* renderer = nullptr;
			std::uint64_t shape = 0;  ///< Key in meshOf, see ShapeOf
			Material material;
			TextureMotion motion;
			float2 palette;  ///< Mean of the palette rows of an effect
			RE::NiTransform world;
			std::uint32_t flags = 0;
			std::uint32_t glow = 0;                      ///< Index in the glow colours, 0 for none
			std::uint32_t planes = 0;                    ///< Number of crossed planes, 0 if the mesh itself is traced
			float4 particles{ 1.0f, 1.0f, 1.0f, 1.0f };  ///< Light scale of an effect: average particle colour, and fill factor of the planes
			Mesh* mesh = nullptr;
			Colors* colors = nullptr;
			Colors* nextColors = nullptr;   ///< Of a changed material. Replace colors once they are baked
			std::uint8_t kind = 0;          ///< EffectKind of an effect
			std::uint8_t room = 0;          ///< 1 + index in rooms, or 0 without one
			Placement pose{};               ///< Its own copy of the mesh in the last pose, if copied
			std::uint64_t walk = 0;         ///< Index of the walk that last visited it
			std::uint64_t movingUntil = 0;  ///< Frame until which its transform is read every frame
			std::uint64_t restsIn = 0;      ///< Index of the first still tree that contains it again, or 0 while it moves
			std::uint64_t shownIn = 0;      ///< Index of the first still tree with its present colours
			std::uint32_t shownGlow = 0;    ///< Offset of the glow in the colours that are traced until then
			std::uint32_t moves = 0;        ///< Moves since it last rested
			bool usable = true;
			bool posed = false;   ///< Posed by its bones
			bool copied = false;  ///< Has its own copy of the mesh to pose
			bool moving = false;  ///< In the moving tree
			bool loose = false;   ///< Belongs to a character, can be pushed by Havok, or is a projectile in flight
			bool drifts = false;  ///< Small and keeps moving, such as a butterfly
			bool hidden = false;  ///< The game does not draw it at the moment
			/** @brief Whether it is only in the loose tree. */
			bool Loose() const { return loose || drifts; }
			/** @brief Whether the next still tree contains it. */
			bool Still() const { return !hidden && Rests(); }
			/** @brief Whether it belongs into the still tree while it is not hidden. */
			bool Rests() const { return !Loose() && (!moving || restsIn); }
		};

		struct MeshResult
		{
			std::uint64_t shape = 0;
			RE::NiPointer<RE::BSGeometry> geometry;
			RE::NiPointer<RE::NiSkinPartition> partition;  ///< Only for skinned meshes
			std::unique_ptr<MeshData> data;
			std::uint64_t hash = 0;
			std::uint64_t generation = 0;
			float milliseconds = 0.0f;
			bool loaded = false;  ///< Not built, as a mesh with this hash exists
		};

		/** @brief A BVH over instances, which are in leaf order. */
		struct InstanceTree
		{
			std::vector<BvhNode> nodes;
			std::vector<BvhInstance> instances;
		};

		struct StillTree
		{
			InstanceTree tree;
			float milliseconds = 0.0f;
			std::uint64_t generation = 0;
			std::uint64_t index = 0;
			bool complete = false;  ///< Nothing was pending when it was requested
		};

		void DrainEvents();
		void Walk();
		void VisitObject(const RE::NiPointer<RE::NiAVObject>& a_visit, std::vector<RE::NiPointer<RE::NiAVObject>>& a_stack, bool a_reported);
		void VisitGeometry(RE::BSGeometry& a_geometry, bool a_reported);
		static bool Accepts(RE::BSGeometry& a_geometry, bool a_posed, bool a_known, std::uint32_t& a_flags);
		static bool AddsLight(RE::BSGeometry& a_geometry, bool a_known);
		static Material ReadEffect(const RE::BSGeometry& a_geometry);
		static std::shared_ptr<const BillboardShape> ReadShape(RE::BSGeometry& a_geometry);
		void ReadParticles(Instance& a_instance);
		void ReadBillboard(Instance& a_instance);
		void FitPlanes(Instance& a_instance, const RE::NiPoint3& a_center, float a_size);
		static Material ReadMaterial(RE::BSGeometry& a_geometry, const Material* a_known);
		static void Steady(Material& a_material, const RE::BSGeometry& a_geometry, TextureMotion& a_motion);
		/** @brief Current emissive colour of a geometry. */
		static float3 ReadGlow(RE::BSGeometry& a_geometry);
		/** @brief Returns the flags with the instance's glow index, and allocates one if it is emissive. */
		std::uint32_t PlaceGlow(Instance& a_instance, std::uint32_t a_flags);
		void UpdateGlows();
		void Remove(std::size_t a_index);
		void Retire(RE::NiPointer<RE::NiRefObject> a_object);
		void Retire(Instance& a_instance);
		void ReleaseData(Instance& a_instance);
		void Release(Released a_released);
		/** @brief Returns false if the still tree on the GPU may still refer to it. */
		bool Free(const Released& a_released);
		void FreeReleased();
		void UpdateTransforms();
		void RequestMesh(Instance& a_instance);
		void PushBuild(const MeshSource& a_source, std::shared_ptr<MeshResult> a_result, std::shared_ptr<std::vector<std::uint8_t>> a_storage);
		bool AllBuilt() const;
		void ReceiveMeshes();
		void AssignData();
		void Bake(const BakeShaders& a_shaders, ID3D11SamplerState* a_sampler);
		void ReceiveStill();
		void RequestStill();
		void Move(Instance& a_instance);
		void Settle(Instance& a_instance);
		/** @brief Builds a small tree and uploads it, apart from its root. */
		BvhNode UploadTree(std::span<const Placement> a_placements, std::uint32_t a_firstNode, std::uint32_t a_firstInstance);
		/** @brief Frees unused meshes, the longest unused first, until the buffers have room for these counts of elements or none is left. */
		void MakeRoom(std::uint32_t a_nodes, std::uint32_t a_triangles, std::uint32_t a_vertices, std::uint32_t a_skin);
		/** @brief The baked samples for a mesh with a material. Allocates them if it is their first user. */
		Colors* UseColors(const Mesh& a_mesh, const Material& a_material, bool a_water);
		void ReleaseColors(Colors& a_colors);
		void ReadPortals();
		std::uint8_t RoomOf(RE::BSGeometry& a_geometry);
		/** @brief Whether an object is below the root of the scene, or below one that only the portal graph lists. */
		bool InScene(const RE::NiAVObject* a_object) const;
		void PushRoots();

		std::vector<Instance> instances;
		std::unordered_map<const RE::BSGeometry*, std::size_t> instanceOf;
		std::unordered_map<std::uint64_t, std::unique_ptr<Mesh>> meshes;  ///< By content
		std::unordered_map<std::uint64_t, std::uint64_t> meshOf;          ///< Mesh hash by shape. 0 while building, or if unusable
		std::unordered_map<std::uint64_t, std::uint32_t> shapeUses;
		std::map<std::pair<std::uint64_t, std::uint64_t>, std::unique_ptr<Colors>> colors;  ///< By mesh hash and material key
		std::vector<std::size_t> waiting;                                                   ///< Instances without a mesh or colours
		bool waitingDirty = false;

		std::vector<RE::NiPointer<RE::NiRefObject>> retired;  ///< Released in EndFrame
		bool updated = false;                                 ///< Update ran this frame
		std::vector<RE::NiPointer<RE::NiAVObject>> walkStack;
		std::vector<const RE::NiAVObject*> portalObjects;  ///< Objects that only the portal graph lists. For comparison only, not referenced
		std::vector<const RE::NiNode*> rooms;              ///< See Rooms
		std::uint32_t thread = 0;                          ///< The one that calls Update. Objects of the game are only released there
		std::uint64_t walkIndex = 1;
		std::uint64_t resetWalk = 1;  ///< Index of the first walk after the last Reset
		std::uint32_t walkFrame = 0;
		std::uint32_t walkedObjects = 0, lastWalked = 0;  ///< Objects visited in this walk and the one before
		std::uint32_t urgentFrames = 0;
		bool hasWater = false;
		std::uint32_t movers = 0;  ///< Instances that the moving tree has to hold
		std::size_t transformCursor = 0;
		std::uint64_t frame = 0;
		std::atomic<std::uint64_t> generation = 1;  ///< Results of earlier ones are dropped. Read by the workers
		bool discontinuity = true;
		bool settled = false;
		const void* currentPlace = nullptr;

		/** @brief a_fast builds a tree of lower quality in a fraction of the time. */
		static InstanceTree BuildTree(std::span<const Placement> a_placements, bool a_fast);
		bool stillDirty = true;
		bool stillBuilding = false;
		std::uint64_t stillRequests = 0;  ///< Index of the last requested still tree
		std::uint64_t lastUnbaked = 0;    ///< Still trees up to this index were requested before the colours were forgotten
		std::uint64_t stillReceived = 0;  ///< Index of the one that is traced
		BvhNode stillRoot{};
		std::mutex resultMutex;
		std::deque<MeshResult> meshResults;
		std::unordered_set<std::uint64_t> loadedMeshes;  ///< Hashes of all meshes
		std::unique_ptr<StillTree> stillResult;
		std::uint32_t pendingMeshes = 0;

		std::vector<RE::BSGeometry*> glowing{ nullptr };  ///< Geometry by glow index. Index 0 is unused
		std::vector<std::uint32_t> freeGlows;
		std::vector<Released> released;
		std::vector<float4> glowColors;
		std::unique_ptr<StructuredBuffer> glowBuffer;
		std::uint32_t glowCapacity = 0;

		std::unique_ptr<BufferPool> nodePool, trianglePool, vertexPool, samplePool, skinPool;
		std::unique_ptr<StructuredBuffer> sceneNodes, sceneInstances;  ///< The top level. See kMostMoving for the layout
		std::uint32_t sceneNodeCapacity = 0, sceneInstanceCapacity = 0;
		std::vector<Placement> movingPlacements, loosePlacements;
		BvhNode movingRoot{}, looseRoot{};
		std::uint32_t placings = 0;                      ///< Counts the calls of Place for scenery
		std::uint32_t loosePlacings = 0;                 ///< And for loose objects
		std::uint32_t posedScenery = 0, posedLoose = 0;  ///< Meshes that the last turns posed
		bool followsLoose = false;                       ///< See Update
		bool looseFilled = false;                        ///< The loose tree on the GPU is not empty
		bool placeDue = false;
		bool joined = false;  ///< The root of the scene is up to date, and the moving tree is empty

		/** @brief Up to 64 triangles or nodes that one thread group of PoseCS processes. Mirrors PoseCS.hlsl. */
		struct PoseBatch
		{
			std::uint32_t from, to, count, mesh;
		};
		/** @brief A posed mesh. Mirrors PoseCS.hlsl. */
		struct PosedMesh
		{
			std::uint32_t firstBone, firstSkin, firstNode, firstTriangle;
		};
		bool Pose(Instance& a_instance);
		void ReleaseCopy(Instance& a_instance);
		void RunPoses(const PoseShaders& a_shaders);
		std::vector<std::vector<PoseBatch>> poseBatches;  ///< The triangles, then the nodes of each tree level
		std::vector<PosedMesh> posedMeshes;
		std::vector<float4> poseBones;  ///< Three matrix rows per bone
		std::unique_ptr<StructuredBuffer> poseBatchBuffer, posedMeshBuffer, poseBoneBuffer;
		std::uint32_t poseBatchCapacity = 0, posedMeshCapacity = 0, poseBoneCapacity = 0;
		std::unique_ptr<ConstantBuffer> poseConstants;
		std::unique_ptr<ConstantBuffer> bakeConstants;
		Statistics statistics;
		std::unique_ptr<Workers> workers;  ///< Declared last, so that its threads stop before other members are destroyed
	};
}
