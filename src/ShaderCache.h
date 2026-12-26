#pragma once

#include <BS_thread_pool.hpp>
#include <atomic>
#include <deque>
#include <efsw/efsw.hpp>
#include <functional>
#include <span>
#include <string_view>
#include <unordered_set>
#include <variant>
#include <vector>
#include <winrt/base.h>

#include "Utils/ContentHash.h"
#include "Utils/WinApi.h"

struct ID3D11ComputeShader;

using namespace std::chrono;

namespace ShaderConstants
{
	struct LightingPS
	{
		static const LightingPS& Get()
		{
			static LightingPS instance{};
			return instance;
		}

		const int32_t NumLightNumShadowLight = 0;
		const int32_t PointLightPosition = 1;
		const int32_t PointLightColor = 2;
		const int32_t DirLightDirection = 3;
		const int32_t DirLightColor = 4;
		const int32_t DirectionalAmbient = 5;
		const int32_t AmbientSpecularTintAndFresnelPower = 6;
		const int32_t MaterialData = 7;
		const int32_t EmitColor = 8;
		const int32_t AlphaTestRef = 9;
		const int32_t ShadowLightMaskSelect = 10;
		const int32_t VPOSOffset = 11;
		const int32_t ProjectedUVParams = 12;
		const int32_t ProjectedUVParams2 = 13;
		const int32_t ProjectedUVParams3 = 14;
		const int32_t SplitDistance = 15;
		const int32_t SSRParams = 16;
		const int32_t WorldMapOverlayParametersPS = 17;
		const int32_t AmbientColor = 18;
		const int32_t FogColor = 19;
		const int32_t ColourOutputClamp = 20;
		const int32_t EnvmapData = 21;
		const int32_t ParallaxOccData = 22;
		const int32_t TintColor = 23;
		const int32_t LODTexParams = 24;
		const int32_t SpecularColor = 25;
		const int32_t SparkleParams = 26;
		const int32_t MultiLayerParallaxData = 27;
		const int32_t LightingEffectParams = 28;
		const int32_t IBLParams = 29;
		const int32_t LandscapeTexture1to4IsSnow = 30;
		const int32_t LandscapeTexture5to6IsSnow = 31;
		const int32_t LandscapeTexture1to4IsSpecPower = 32;
		const int32_t LandscapeTexture5to6IsSpecPower = 33;
		const int32_t SnowRimLightParameters = 34;
		const int32_t CharacterLightParams = 35;
		const int32_t PBRFlags = 36;
		const int32_t PBRParams1 = 37;
		const int32_t LandscapeTexture2PBRParams = 38;
		const int32_t LandscapeTexture3PBRParams = 39;
		const int32_t LandscapeTexture4PBRParams = 40;
		const int32_t LandscapeTexture5PBRParams = 41;
		const int32_t LandscapeTexture6PBRParams = 42;
		const int32_t PBRParams2 = 43;
		const int32_t LandscapeTexture1GlintParameters = 44;
		const int32_t LandscapeTexture2GlintParameters = 45;
		const int32_t LandscapeTexture3GlintParameters = 46;
		const int32_t LandscapeTexture4GlintParameters = 47;
		const int32_t LandscapeTexture5GlintParameters = 48;
		const int32_t LandscapeTexture6GlintParameters = 49;

		const int32_t MaterialObjectRGBScale = 50;  // Projected material RGB scale in xyz, fuzz roughness in w

		const int32_t ShadowSampleParam = -1;
		const int32_t EndSplitDistances = -1;
		const int32_t StartSplitDistances = -1;
		const int32_t DephBiasParam = -1;
		const int32_t ShadowLightParam = -1;
		const int32_t ShadowMapProj = -1;
		const int32_t InvWorldMat = -1;
		const int32_t PreviousWorldMat = -1;
	};

	struct GrassPS
	{
		static const GrassPS& Get()
		{
			static GrassPS instance{};
			return instance;
		}

		const int32_t WorldViewProj = 0;
		const int32_t WorldView = 1;
		const int32_t World = 2;
		const int32_t PreviousWorld = 3;
		const int32_t FogNearColor = 4;
		const int32_t WindVector = 5;
		const int32_t WindTimer = 6;
		const int32_t DirLightDirection = 7;
		const int32_t PreviousWindTimer = 8;
		const int32_t DirLightColor = 9;
		const int32_t AlphaParam1 = 10;
		const int32_t AmbientColor = 11;
		const int32_t AlphaParam2 = 12;
		const int32_t ScaleMask = 13;

		const int32_t PBRFlags = 14;
		const int32_t PBRParams1 = 15;
		const int32_t PBRParams2 = 16;
		const int32_t PBRParams3 = 17;
		const int32_t PBRParams4 = 18;
		const int32_t PBRParams5 = 19;
	};

	struct EffectPS
	{
		static const EffectPS& Get()
		{
			static EffectPS instance{};
			return instance;
		}

		const int32_t PropertyColor = 0;
		const int32_t AlphaTestRef = 1;
		const int32_t MembraneRimColor = 2;
		const int32_t MembraneVars = 3;
		const int32_t PLightPositionX = 4;
		const int32_t PLightPositionY = 5;
		const int32_t PLightPositionZ = 6;
		const int32_t PLightingRadiusInverseSquared = 7;
		const int32_t PLightColorR = 8;
		const int32_t PLightColorG = 9;
		const int32_t PLightColorB = 10;
		const int32_t DLightColor = 11;
		const int32_t VPOSOffset = 12;
		const int32_t CameraData = 13;
		const int32_t FilteringParam = 14;
		const int32_t BaseColor = 15;
		const int32_t BaseColorScale = 16;
		const int32_t LightingInfluence = 17;
		const int32_t ExtendedFlags = 18;
	};
}

namespace SIE
{
	enum class ShaderClass
	{
		Vertex,
		Pixel,
		Compute,
		Total,
	};

	class ShaderCompilationTask
	{
	public:
		enum Status
		{
			Pending,
			Failed,
			Completed
		};
		ShaderCompilationTask(ShaderClass shaderClass, const RE::BSShader& shader,
			uint32_t descriptor, bool a_precompile = false);
		/** @brief Compiles the shader, writing the result to the ShaderCache. */
		void Perform() const;

		/** @brief Returns a unique hash identifying this shader class, type, and descriptor combo. */
		size_t GetId() const;
		/** @brief Returns the id GetId() would give a task for this shader class, type, and descriptor. */
		static size_t MakeId(ShaderClass a_shaderClass, RE::BSShader::Type a_type, uint32_t a_descriptor);
		/** @brief Returns a human-readable string describing this task (shader file, class, defines). */
		std::string GetString() const;

		/**
		 * LPT scheduling score: higher = more expensive = should be dispatched first.
		 * Based on shader type, class, descriptor complexity, and known heavy defines.
		 * Computed once at construction and cached.
		 */
		/** Gets the cached LPT scheduling priority. */
		int GetPriority() const { return cachedPriority; }
		/** @brief Records the QPC timestamp when this task was enqueued. */
		void SetEnqueuedQpc(int64_t qpc) { enqueuedQpc = qpc; }
		/** @brief Gets the QPC timestamp when this task was enqueued. */
		int64_t GetEnqueuedQpc() const { return enqueuedQpc; }
		/** @brief Whether this task was requested only to populate the startup cache. */
		bool IsPrecompile() const { return precompile; }
		/** @brief Keeps a queued startup task when rendering requests the same permutation. */
		void RequireForRendering() { precompile = false; }

		bool operator==(const ShaderCompilationTask& other) const;

	protected:
		ShaderClass shaderClass;
		const RE::BSShader& shader;
		uint32_t descriptor;

	private:
		static int ComputePriority(ShaderClass shaderClass, const RE::BSShader& shader, uint32_t descriptor);
		int cachedPriority;
		int64_t enqueuedQpc = 0;
		bool precompile = false;
	};
}

template <>
struct std::hash<SIE::ShaderCompilationTask>
{
	std::size_t operator()(const SIE::ShaderCompilationTask& task) const noexcept
	{
		return task.GetId();
	}
};

struct TaskPriorityLess
{
	bool operator()(const SIE::ShaderCompilationTask& a, const SIE::ShaderCompilationTask& b) const
	{
		if (a.GetPriority() != b.GetPriority()) {
			return a.GetPriority() < b.GetPriority();
		}
		return a.GetId() < b.GetId();
	}
};

namespace SIE
{
	/**
	 * Threshold above which a shader task is considered "heavy" and benefits
	 * from P-core placement on hybrid CPUs. Used for thread-priority hints,
	 * telemetry, and developer-facing diagnostics.
	 */
	constexpr int kHeavyPriorityThreshold = 500;

	class ShaderCache;

	class CompilationSet
	{
		friend class ShaderCache;

	public:
		LARGE_INTEGER lastReset;
		LARGE_INTEGER lastCalculation;
		std::atomic<int64_t> completionTime;  // When compilation completed (QuadPart equivalent)
		LARGE_INTEGER frequency;
		LARGE_INTEGER totalTime = { 0 };

		CompilationSet()
		{
			QueryPerformanceFrequency(&frequency);
			QueryPerformanceCounter(&lastReset);
			QueryPerformanceCounter(&lastCalculation);
			completionTime.store(0, std::memory_order_relaxed);
		}

		/** @brief Blocks until a dispatch slot and some work (a queued permutation-matrix
		 *  task, or -- only once the matrix is empty -- a queued aux closure) are both
		 *  available, or the stop token is signalled. The matrix always wins admission
		 *  over aux when both are ready, preserving LPT priority ordering. */
		std::optional<std::variant<ShaderCompilationTask, std::function<void()>>> TryTakeNext(ShaderCache& shaderCache, std::stop_token stoken);
		/** @brief Enqueues a task for compilation. */
		void Add(const ShaderCompilationTask& task);
		/** @brief Marks a task as finished and records its timing metrics. */
		void Complete(const ShaderCompilationTask& task);
		/** @brief Frees a dispatch slot and wakes TryTakeNext(). Call even on a stale-generation
		 *  task -- it still held a real slot, and nothing else wakes a waiter blocked on it. */
		void ReleaseDispatchSlot();
		/** @brief Queues a compile closure that isn't a ShaderCompilationTask (currently:
		 *  standalone compute-shader compiles from PostProcessFeature::CompileComputeShadersAsync)
		 *  to share the same dispatchedTasksInFlight budget as the main permutation matrix,
		 *  instead of being submitted to compilationPool independently of it. Wakes TryTakeNext(). */
		void EnqueueAux(std::function<void()> work);
		/** @brief Resets all task queues and counters for a fresh compilation pass. */
		void Clear();
		/** @brief Formats a millisecond duration into a human-readable time string. */
		static std::string GetHumanTime(double a_totalMs);
		/** @brief Returns elapsed time alone or with the compilation statistics. */
		std::string GetStatsString(bool a_timeOnly = false);
		std::atomic<uint64_t> completedTasks = 0;
		std::atomic<uint64_t> totalTasks = 0;
		std::atomic<uint64_t> failedTasks = 0;
		std::atomic<uint32_t> dispatchedTasksInFlight = 0;  // Admission budget enforced by TryTakeNext()
		std::atomic<uint64_t> cacheHitTasks = 0;            // number of compiles of a previously seen shader combo
		std::atomic<uint64_t> diskHitTasks = 0;             // tasks resolved from disk cache rather than compiled
		std::atomic<uint64_t> contentDedupeTasks = 0;       // compiles skipped because identical preprocessed code had already compiled this session
		std::atomic<uint64_t> contentStoreHitTasks = 0;     // compiles skipped because the persistent shader store held an identical blob
		std::atomic<uint64_t> slowTasks = 0;                // shaders taking >= 2s
		std::atomic<uint64_t> verySlowTasks = 0;            // shaders taking >= 8s
		std::atomic<uint32_t> heavyTasksInFlight = 0;       // number of dispatched heavy (>= kHeavyPriorityThreshold) tasks still running
		std::mutex compilationMutex;

		/** Per-task timing record stored for post-mortem analysis and developer UI. */
		struct SlowTaskRecord
		{
			std::string key;  // ShaderCompilationTask::GetString() — "fxpFile:Class:defines"
			double elapsedMs = 0.0;
			double queueWaitMs = 0.0;
			int priority = 0;               // estimated compile weight (see ComputePriority)
			int defineCount = 0;            // popcount of descriptor — active define permutations
			uintmax_t sourceSizeBytes = 0;  // HLSL source file size at compile time
		};

		/** On-demand parallelism metrics derived from task timings. */
		struct ParallelismStats
		{
			double workMs = 0.0;                  // W = sum of all task times
			double spanMs = 0.0;                  // S ~= longest single task
			double makespanMs = 0.0;              // T_p = wall-clock compile duration
			double avgParallelism = 0.0;          // W / S
			double infiniteCoreEfficiency = 0.0;  // S / T_p
			double infiniteCoreGapPercent = 0.0;  // 100 * (1 - S / T_p)
			double avgQueueWaitMs = 0.0;          // average enqueue -> dispatch delay
			double maxQueueWaitMs = 0.0;          // worst enqueue -> dispatch delay
			size_t sampleCount = 0;
		};

		/**
		 * All per-task timing records for this build (appended from multiple threads).
		 * Protected by slowTasksMutex.
		 */
		std::vector<SlowTaskRecord> slowTaskRecords;
		mutable std::mutex slowTasksMutex;

		/** @brief Returns a copy of the N records with the highest elapsedMs, sorted descending. */
		std::vector<SlowTaskRecord> GetTopSlowTasks(size_t n = 3) const;

		/** @brief Computes parallelism metrics on demand from collected task timings. */
		std::optional<ParallelismStats> GetParallelismStats() const;

	private:
		/** Tasks awaiting dispatch, ordered by cached priority and task id. */
		std::set<ShaderCompilationTask, TaskPriorityLess> availableTasks;
		/** Queued tasks the game asked for during background compilation; dispatched before availableTasks. */
		std::set<ShaderCompilationTask, TaskPriorityLess> demandedTasks;
		std::set<ShaderCompilationTask, TaskPriorityLess> tasksInProgress;
		std::set<ShaderCompilationTask, TaskPriorityLess> processedTasks;  // completed or failed
		std::deque<std::function<void()>> pendingAuxTasks;                 // see EnqueueAux/TryTakeNext
		std::condition_variable_any conditionVariable;
	};

	struct ShaderCacheResult
	{
		winrt::com_ptr<ID3DBlob> blob;
		ShaderCompilationTask::Status status;
		system_clock::time_point compileTime = system_clock::now();
		bool loadedFromDisk = false; /**< true when the shader blob was read from the disk cache rather than compiled */
	};

	namespace SShaderCache
	{
		/** @brief Extracts the technique field (bits 24-29) from a shader descriptor. */
		constexpr uint32_t GetTechnique(uint32_t a_descriptor)
		{
			return 0x3F & (a_descriptor >> 24);
		}

		struct VertexShaderDeleter
		{
			void operator()(RE::BSGraphics::VertexShader* shader) const noexcept
			{
				std::destroy_at(shader);
				delete[] reinterpret_cast<uint8_t*>(shader);
			}
		};

		using VertexShaderPtr = std::unique_ptr<RE::BSGraphics::VertexShader, VertexShaderDeleter>;

		/** @brief Reads a cached blob, deleting the file and returning null when it is unreadable or not intact DXBC. */
		winrt::com_ptr<ID3DBlob> ReadIntactBlob(const std::wstring& diskPath);

		/** @brief Writes through a sibling temp file and a rename, so a crash mid-write cannot leave a torn blob at diskPath. */
		bool WriteBlobAtomic(const std::wstring& diskPath, ID3DBlob* blob);

		/** @brief The persistent shader store's blob for a CompileDedupe key, or null on a miss or while the store is off. */
		winrt::com_ptr<ID3DBlob> ReadContentStore(const Util::ContentHash::Hash128& a_key);

		/** @brief Adds a blob to the persistent shader store under a CompileDedupe key; does nothing while the store is off. */
		void WriteContentStore(const Util::ContentHash::Hash128& a_key, ID3DBlob* a_blob);
	}

	class UpdateListener;

	class ShaderCache
	{
	public:
		static ShaderCache& Instance()
		{
			static ShaderCache instance;
			return instance;
		}

		/** @brief Returns true if the shader type is one Community Shaders can replace. */
		inline static bool IsSupportedShader(const RE::BSShader::Type type)
		{
			return type == RE::BSShader::Type::Lighting ||
			       type == RE::BSShader::Type::BloodSplatter ||
			       type == RE::BSShader::Type::DistantTree ||
			       type == RE::BSShader::Type::Sky ||
			       type == RE::BSShader::Type::Grass ||
			       type == RE::BSShader::Type::Particle ||
			       type == RE::BSShader::Type::Water ||
			       type == RE::BSShader::Type::Effect ||
			       type == RE::BSShader::Type::Utility ||
			       type == RE::BSShader::Type::ImageSpace;
		}

		/** @brief Returns true if the shader type is one Community Shaders can replace. */
		inline static bool IsSupportedShader(const RE::BSShader& shader)
		{
			return IsSupportedShader(shader.shaderType.get());
		}

		/** @brief Returns true if the HLSL source file exists on disk for this shader. */
		inline static bool IsShaderSourceAvailable(const RE::BSShader& shader);

		/** @brief Returns true if any shader compilation tasks are in progress. */
		bool IsCompiling();
		/** Gets whether the shader cache is enabled. */
		bool IsEnabled() const;
		/** Sets whether the shader cache is enabled. */
		void SetEnabled(bool value);
		/** Gets whether shader compilation is asynchronous. */
		bool IsAsync() const;
		/** Sets whether shader compilation is asynchronous. */
		void SetAsync(bool value);
		/** Gets whether compiled shaders are dumped to disk as raw blobs. */
		bool IsDump() const;
		/** Sets whether compiled shaders are dumped to disk as raw blobs. */
		void SetDump(bool value);
		/** @brief Signals all compilation threads to stop and clears pending tasks. */
		void StopCompilation();

		/** Gets whether the persistent disk cache is enabled. */
		bool IsDiskCache() const;
		/** Sets whether the persistent disk cache is enabled. */
		void SetDiskCache(bool value);
		/** @brief Whether shaders compile with debug info: Developer Mode, or RenderDoc attached. */
		static bool IsDebugCompile();
		/**
		 * @brief Deletes the on-disk shader cache directory.
		 * @param a_keepContentStore Keep the persistent shader store, whose blobs stay valid because they are keyed by their own inputs.
		 */
		void DeleteDiskCache(bool a_keepContentStore = false);
		/** @brief True after a user action cleared every shader, until the menu banner is dismissed. */
		bool IsRecachePending() const { return recachePending; }
		void SetRecachePending(bool value) { recachePending = value; }
		/** @brief Validates disk cache integrity against current shader sources and feature set. */
		void ValidateDiskCache();
		/** @brief Writes cache metadata (version, feature list) to the disk cache directory. */
		void WriteDiskCacheInfo();
		/** Gets whether unchanged shaders are skipped during recompilation. */
		bool IsSkipUnchangedShaders() const;
		/** Sets whether unchanged shaders are skipped during recompilation. */
		void SetSkipUnchangedShaders(bool value);
		/** Gets whether the filesystem watcher for hot-reload is active. */
		bool UseFileWatcher() const;
		/** Sets whether the filesystem watcher for hot-reload is active. */
		void SetFileWatcher(bool value);

		/** @brief Starts the efsw filesystem watcher for shader hot-reload. */
		void StartFileWatcher();
		/** @brief Stops the filesystem watcher and releases its resources. */
		void StopFileWatcher();

		/**
		 * @brief Updates the shader modification time for the given shader type.
		 *
		 * This function checks if the shader's file modification time has changed or
		 * forces an update based on the a_forceUpdate flag. If the file does not exist,
		 * or the shader type is invalid, the update is skipped.
		 *
		 * @param a_type The shader type as a string (case insensitive).
		 * @param a_forceUpdate If true, forces an update regardless of the actual file modification time.
		 * @return true if the shader modification time was updated, false otherwise.
		 */
		bool UpdateShaderModifiedTime(const std::string& a_type, boolean a_forceUpdate = false);
		/**
		 * @brief Checks if the shader has been modified since the given time.
		 *
		 * This function compares the shader's last modification time against the provided
		 * time point to determine if it has been updated.
		 *
		 * @param a_type The shader type as a string (case insensitive).
		 * @param a_current The time point to compare against.
		 * @return true if the shader has been modified after the given time point, false otherwise.
		 */
		bool ShaderModifiedSince(const std::string& a_type, system_clock::time_point a_current);

		void Clear();
		void Reload(const std::function<void()>& activate);
		void Clear(RE::BSShader::Type a_type);
		/**
   		* @brief Clears and marks shaders for recompilation based on the given path.
 		*
 		* This function looks up the provided `a_path` in the `hlslToShaderMap`.
		* If the path exists in the map, it iterates through all the shader entries associated
		* with that path, clears the shaders, and marks them for recompilation by updating their
		* modified times, and logs the operation.
		*
		* @param a_path The file path associated with the shaders to be marked for recompilation.
		*
		* @returns bool whether a shader was found in the `hlslToShaderMap`
		*
		* @note The function assumes that `a_path` corresponds to shaders stored in `hlslToShaderMap`.
		* If the path is not found in the map, the function does nothing. Also, only files compiled
		* during session will be identified. Disk cached shaders will not be cleared and a further
		* cache clear may be necessary.
		*
		* @threadsafe The function locks the internal map (`mapMutex`) to ensure thread safety when
		* accessing or modifying shared shader map data.
		*/
		bool Clear(const std::string& a_path);

		/**
		 * @brief Publishes a compile result and wakes threads waiting on its key.
		 * @param a_key The key ClaimCompilation was given; empty recomputes it from the current defines, which a
		 *        runtime define change since the claim would make differ and leave the claimed key Pending.
		 */
		bool AddCompletedShader(ShaderClass shaderClass, const RE::BSShader& shader, uint32_t descriptor, winrt::com_ptr<ID3DBlob> a_blob, bool fromDisk = false, const std::string& a_key = {});

		enum class ClaimResult
		{
			CacheHit,  // Already compiled; use the returned blob
			Claimed,   // Claimed as Pending; caller must compile and call AddCompletedShader
			Failed     // Previous attempt failed; skipped until invalidation drops the entry
		};
		std::pair<ClaimResult, winrt::com_ptr<ID3DBlob>> ClaimCompilation(const std::string& key);
		void ResolvePendingFailure(const std::string& key);

		winrt::com_ptr<ID3DBlob> GetCompletedShader(const std::string& a_key);
		winrt::com_ptr<ID3DBlob> GetCompletedShader(const SIE::ShaderCompilationTask& a_task);
		winrt::com_ptr<ID3DBlob> GetCompletedShader(ShaderClass shaderClass, const RE::BSShader& shader, uint32_t descriptor);
		bool IsShaderLoadedFromDisk(const std::string& a_key);
		ShaderCompilationTask::Status GetShaderStatus(const std::string& a_key);
		std::string GetShaderStatsString(bool a_timeOnly = false);

		/** @brief Requests a vertex shader; startup precompiles (a_precompile) are skipped in background mode. */
		RE::BSGraphics::VertexShader* GetVertexShader(const RE::BSShader& shader, uint32_t descriptor, bool a_precompile = false);
		/** @brief Requests a pixel shader; startup precompiles (a_precompile) are skipped in background mode. */
		RE::BSGraphics::PixelShader* GetPixelShader(const RE::BSShader& shader,
			uint32_t descriptor, bool a_precompile = false);
		bool HasPixelShaders(RE::BSShader::Type type, std::span<const uint32_t> descriptors);
		RE::BSGraphics::ComputeShader* GetComputeShader(const RE::BSShader& shader,
			uint32_t descriptor);

		/// Callback fired once a standalone compute shader finishes compiling or
		/// loads from disk. Runs on a compilation-pool worker thread; the pointer
		/// is null on failure (never throws). The caller owns thread-safe storage.
		/// A non-null pointer is one owned reference: the callback must either
		/// take ownership (e.g. winrt::com_ptr::attach) or Release() it.
		using ComputeShaderReadyCallback = std::function<void(ID3D11ComputeShader*)>;

		/// Shader class selector for the standalone (non-BSShader) async compile path.
		enum class StandaloneShaderClass
		{
			Vertex,
			Pixel,
			Compute
		};

		/// Same contract as ComputeShaderReadyCallback, but for any shader class;
		/// the pointer is the matching ID3D11VertexShader / ID3D11PixelShader /
		/// ID3D11ComputeShader interface.
		using StandaloneShaderReadyCallback = std::function<void(ID3D11DeviceChild*)>;

		/// @brief Compile (or load from the persistent shader store) a standalone vertex/pixel/compute
		///        shader on the shared compilation pool, off the calling thread.
		/// @param sourcePath  HLSL source path under Data/Shaders (e.g.
		///                    Data\\Shaders\\PostProcessing\\Vignette\\vignette.ps.hlsl).
		/// @param entryPoint  HLSL entry function name.
		/// @param defines     Preprocessor macro name/value pairs; the caller must
		///                    keep each string alive until the callback fires
		///                    (string literals satisfy this).
		/// @param shaderClass Which shader stage to compile for.
		/// @param onReady     Invoked exactly once when the shader is ready.
		void EnqueueStandaloneShaderCompile(
			std::wstring sourcePath,
			std::string entryPoint,
			std::vector<std::pair<const char*, const char*>> defines,
			StandaloneShaderClass shaderClass,
			StandaloneShaderReadyCallback onReady);

		/// @brief Compile (or load from the persistent shader store) a standalone compute shader
		///        through Util::CompileShader on the shared compilation pool, off the calling thread.
		/// @param sourcePath  HLSL source path under Data/Shaders (e.g.
		///                    Data\\Shaders\\PostProcessing\\DoF\\dof.cs.hlsl).
		/// @param entryPoint  HLSL entry function name.
		/// @param defines     Preprocessor macro name/value pairs; the caller must
		///                    keep each string alive until the callback fires
		///                    (string literals satisfy this).
		/// @param onReady     Invoked exactly once when the shader is ready.
		void EnqueueComputeShaderCompile(
			std::wstring sourcePath,
			std::string entryPoint,
			std::vector<std::pair<const char*, const char*>> defines,
			ComputeShaderReadyCallback onReady);

		RE::BSGraphics::VertexShader* MakeAndAddVertexShader(const RE::BSShader& shader,
			uint32_t descriptor);
		RE::BSGraphics::PixelShader* MakeAndAddPixelShader(const RE::BSShader& shader,
			uint32_t descriptor);
		RE::BSGraphics::ComputeShader* MakeAndAddComputeShader(const RE::BSShader& shader,
			uint32_t descriptor);

		static std::string GetDefinesString(const RE::BSShader& shader, uint32_t descriptor);
		/** @brief Returns the engine and feature defines for compiling a matching shader technique. */
		static std::vector<std::pair<const char*, const char*>> GetTechniqueDefines(const RE::BSShader& shader, uint32_t descriptor);

		uint64_t GetCachedHitTasks();
		uint64_t GetCompletedTasks();
		uint64_t GetFailedTasks();
		/**
		 * @brief Count currently failed shader entries in the shader map.
		 *
		 * This inspects the `shaderMap` under lock and returns the number of
		 * entries whose status is `ShaderCompilationTask::Status::Failed`.
		 */
		uint64_t GetCurrentFailedCount();
		uint64_t GetTotalTasks();
		/** @brief Standalone compiles queued or running, which IsCompiling() does not count. */
		uint32_t GetStandalonePending() const { return standalonePending.load(std::memory_order_relaxed); }
		uint64_t GetDiskHitTasks();
		uint64_t GetContentDedupeTasks();
		void IncCacheHitTasks();
		void IncContentDedupeTasks();
		/** @brief Number of compiles satisfied by the persistent shader store in the current batch. */
		uint64_t GetContentStoreHitTasks();
		/** @brief Counts a compile satisfied by the persistent shader store. */
		void IncContentStoreHitTasks();
		/** @brief Deletes every blob in the persistent shader store, whether or not the setting is on. */
		void ClearContentStore();
		/** @brief Applies the store size limit setting now, evicting least recently used shaders if it was lowered. */
		void ApplyContentStoreLimit();
		/** @brief Where the persistent shader store lives and how much it holds. */
		struct ContentStoreUsage
		{
			std::string path;  ///< Absolute, UTF-8
			uint64_t blobs = 0;
			uint64_t bytes = 0;
			uint64_t maxBytes = 0;
		};
		/** @brief Measures the persistent shader store on disk; usable while the setting is off. */
		ContentStoreUsage GetContentStoreUsage();
		void ToggleErrorMessages();
		void DisableShaderBlocking();
		void IterateShaderBlock(bool a_forward = true);
		bool IsHideErrors();

		// Overlay stats
		int GetHeavyTasksInFlight();
		uint64_t GetSlowTasks();
		uint64_t GetVerySlowTasks();

		/** @brief Returns a copy of the top-N slowest task records from the last build, sorted descending. */
		std::vector<CompilationSet::SlowTaskRecord> GetTopSlowTasks(size_t n = 3);
		std::optional<CompilationSet::ParallelismStats> GetParallelismStats();

		/**
		 * @brief Clears all shaders of a specific type from the shader map.
		 *
		 * This function removes all shaders of the specified type (`RE::BSShader::Type`) from the shader map.
		 *
		 * @param a_type The shader type (e.g., Grass, Sky, Water) to be cleared from the map.
		 */
		void ClearShaderMap(RE::BSShader::Type a_type);
		void InsertModifiedShaderMap(const std::string& a_shader, std::chrono::time_point<std::chrono::system_clock> a_time);
		std::chrono::time_point<std::chrono::system_clock> GetModifiedShaderMapTime(const std::string& a_shader);

		ShaderFileDependencyTracker* GetDependencyTracker() { return dependencyTracker.get(); }

		static constexpr int32_t kLowCoreCompilationThreadThreshold = 8;
		static constexpr int32_t kLowCoreReservedCompilationThreads = 1;
		static constexpr int32_t kDefaultReservedCompilationThreads = 2;

		static int32_t GetDefaultCompilationThreadCount()
		{
			const auto threadCount = static_cast<int32_t>(std::thread::hardware_concurrency());
			const auto reservedThreads = threadCount <= kLowCoreCompilationThreadThreshold ? kLowCoreReservedCompilationThreads : kDefaultReservedCompilationThreads;
			return std::max(threadCount - reservedThreads, 1);
		}

		// Reserve fewer threads on low-core systems to avoid overly slow startup compilation.
		// Management and file watcher run on dedicated jthreads, not pool slots.
		// Background (in-game): half of P-cores only, to avoid starving the render thread.
		int32_t compilationThreadCount = GetDefaultCompilationThreadCount();
		int32_t backgroundCompilationThreadCount = std::max(static_cast<int32_t>(Util::GetPerformanceCoreCount()) / 2, 1);
		BS::thread_pool<> compilationPool{ static_cast<std::size_t>(compilationThreadCount) };
		std::jthread managementJthread;  // dedicated thread for ManageCompilationSet (not in pool)
		/** @brief Switches compilation mode, dropping unstarted precompiles when entering background mode, and wakes the dispatcher. */
		void SetBackgroundCompilation(bool value);
		std::atomic_bool backgroundCompilation{ false };
		std::atomic<uint32_t> standalonePending{ 0 };  ///< EnqueueStandaloneShaderCompile calls whose callback has not returned.
		bool menuLoaded = false;

		enum class LightingShaderTechniques
		{
			None = 0,
			Envmap = 1,
			Glowmap = 2,
			Parallax = 3,
			Facegen = 4,
			FacegenRGBTint = 5,
			Hair = 6,
			ParallaxOcc = 7,
			MTLand = 8,
			LODLand = 9,
			Snow = 10,  // unused
			MultilayerParallax = 11,
			TreeAnim = 12,
			LODObjects = 13,
			MultiIndexSparkle = 14,
			LODObjectHD = 15,
			Eye = 16,
			Cloud = 17,  // unused
			LODLandNoise = 18,
			MTLandLODBlend = 19,
		};

		/** @brief Lighting pass enum of the first technique (None, no flags). */
		static constexpr uint32_t LightingTechniqueStart = 0x4800002D;

		/** @brief Decodes the lighting technique from a Lighting shader descriptor. */
		static constexpr LightingShaderTechniques GetLightingTechnique(uint32_t a_descriptor)
		{
			return static_cast<LightingShaderTechniques>(SShaderCache::GetTechnique(a_descriptor));
		}

		/** @brief Decodes the lighting technique from a Lighting shader pass enum. */
		static constexpr LightingShaderTechniques GetLightingPassTechnique(uint32_t a_passEnum)
		{
			return GetLightingTechnique(a_passEnum - LightingTechniqueStart);
		}

		enum class LightingShaderFlags : uint32_t
		{
			VC = 1 << 0,
			Skinned = 1 << 1,
			ModelSpaceNormals = 1 << 2,
			// Bits 3-8 hold light counts in raw techniques and are free in vanilla shader descriptors.
			// Community Shaders start
			TruePbr = 1 << 3,
			Deferred = 1 << 4,
			LandscapeSeams = 1 << 5,  // Runtime pixel bit: stripped from lookups, read by Lighting.hlsl
			PbrMato = 1 << 6,         // Pixel descriptor only; raw techniques carry a shadow light count here.
			OIT = 1 << 7,             // Pixel descriptor only; masked before VanillaGetLightingShaderDefines.
			// Community Shaders end
			Specular = 1 << 9,
			SoftLighting = 1 << 10,
			RimLighting = 1 << 11,
			BackLighting = 1 << 12,
			ShadowDir = 1 << 13,
			DefShadow = 1 << 14,
			ProjectedUV = 1 << 15,
			AnisoLighting = 1 << 16,  // Reused for glint with PBR
			AmbientSpecular = 1 << 17,
			WorldMap = 1 << 18,
			BaseObjectIsSnow = 1 << 19,
			DoAlphaTest = 1 << 20,
			Snow = 1 << 21,
			CharacterLight = 1 << 22,
			AdditionalAlphaMask = 1 << 23
		};

		enum class BloodSplatterShaderTechniques
		{
			Splatter = 0,
			Flare = 1,
		};

		enum class DistantTreeShaderTechniques
		{
			DistantTreeBlock = 0,
			Depth = 1,
		};

		enum class DistantTreeShaderFlags
		{
			Deferred = 1 << 8,
			AlphaTest = 1 << 16,
		};

		enum class SkyShaderTechniques
		{
			SunOcclude = 0,
			SunGlare = 1,
			MoonAndStarsMask = 2,
			Stars = 3,
			Clouds = 4,
			CloudsLerp = 5,
			CloudsFade = 6,
			Texture = 7,
			Sky = 8,
		};

		enum class GrassShaderTechniques
		{
			RenderDepthStencil = 7,
			RenderDepth = 8,
			TruePbr = 9,
		};

		/** @brief Decodes the grass technique from a Grass shader descriptor. */
		static constexpr GrassShaderTechniques GetGrassTechnique(uint32_t a_descriptor)
		{
			return static_cast<GrassShaderTechniques>(a_descriptor & 0b1111);
		}

		enum class GrassShaderFlags
		{
			AlphaTest = 0x10000,
			SimpleShading = 0x20000,
			PbrNoFuzz = 0x40000,
			PbrNoDisplacement = 0x80000,
		};

		enum class ParticleShaderTechniques
		{
			Particles = 0,
			ParticlesGryColor = 1,
			ParticlesGryAlpha = 2,
			ParticlesGryColorAlpha = 3,
			EnvCubeSnow = 4,
			EnvCubeRain = 5,
		};

		enum class WaterShaderTechniques
		{
			Underwater = 8,  // 0x8
			Lod = 9,         // 0x9
			Stencil = 10,    // 0xA
			Simple = 11,     // 0xB
		};

		enum class WaterShaderFlags
		{
			Vc = 1 << 0,                // 0x1
			NormalTexCoord = 1 << 1,    // 0x2
			Reflections = 1 << 2,       // 0x4
			Refractions = 1 << 3,       // 0x8
			Depth = 1 << 4,             // 0x10
			Interior = 1 << 5,          // 0x20
			Wading = 1 << 6,            // 0x40
			VertexAlphaDepth = 1 << 7,  // 0x80
			Cubemap = 1 << 8,           // 0x100
			Flowmap = 1 << 9,           // 0x200
			BlendNormals = 1 << 10,     // 0x400
		};

		enum class EffectShaderFlags
		{
			Vc = 1 << 0,
			TexCoord = 1 << 1,
			TexCoordIndex = 1 << 2,
			Skinned = 1 << 3,
			Normals = 1 << 4,
			BinormalTangent = 1 << 5,
			Texture = 1 << 6,
			IndexedTexture = 1 << 7,
			Falloff = 1 << 8,
			AddBlend = 1 << 10,
			MultBlend = 1 << 11,
			Particles = 1 << 12,
			StripParticles = 1 << 13,
			Blood = 1 << 14,
			Membrane = 1 << 15,
			Lighting = 1 << 16,
			ProjectedUv = 1 << 17,
			Soft = 1 << 18,
			GrayscaleToColor = 1 << 19,
			GrayscaleToAlpha = 1 << 20,
			IgnoreTexAlpha = 1 << 21,
			MultBlendDecal = 1 << 22,
			AlphaTest = 1 << 23,
			SkyObject = 1 << 24,
			MsnSpuSkinned = 1 << 25,
			MotionVectorsNormals = 1 << 26,
			Deferred = 1 << 27,
			OIT = 1 << 28,
		};

		enum class UtilityShaderFlags : uint64_t
		{
			Vc = 1 << 0,
			Texture = 1 << 1,
			Skinned = 1 << 2,
			Normals = 1 << 3,
			BinormalTangent = 1 << 4,
			AlphaTest = 1 << 7,
			LodLandscape = 1 << 8,
			RenderNormal = 1 << 9,
			RenderNormalFalloff = 1 << 10,
			RenderNormalClamp = 1 << 11,
			RenderNormalClear = 1 << 12,
			RenderDepth = 1 << 13,
			RenderShadowmap = 1 << 14,
			RenderShadowmapClamped = 1 << 15,
			GrayscaleToAlpha = 1 << 15,
			RenderShadowmapPb = 1 << 16,
			AdditionalAlphaMask = 1 << 16,
			DepthWriteDecals = 1 << 17,
			DebugShadowSplit = 1 << 18,
			DebugColor = 1 << 19,
			GrayscaleMask = 1 << 20,
			RenderShadowmask = 1 << 21,
			RenderShadowmaskSpot = 1 << 22,
			RenderShadowmaskPb = 1 << 23,
			RenderShadowmaskDpb = 1 << 24,
			RenderBaseTexture = 1 << 25,
			TreeAnim = 1 << 26,
			LodObject = 1 << 27,
			LocalMapFogOfWar = 1 << 28,
			OpaqueEffect = 1 << 29,
			TruePbr = 1 << 30,
		};

		// Shader blocking data for developer mode
		int blockedKeyIndex = -1;  // index in shaderMap; negative value indicates disabled
		enum class ParticleShaderFlags : uint32_t
		{
			OIT = 1UL << 15,
		};

		std::string blockedKey = "";
		std::vector<uint32_t> blockedIDs;  // more than one descriptor could be blocked based on shader hash

		// Active shader tracking for developer mode
		struct ActiveShaderInfo
		{
			std::string key;
			RE::BSShader::Type shaderType;
			ShaderClass shaderClass;
			uint32_t descriptor;
			std::wstring diskPath;
			uint32_t drawCalls = 0;
			bool isActive = false;  // Used in current/recent frames
			std::chrono::steady_clock::time_point lastUsed;

			bool operator<(const ActiveShaderInfo& other) const
			{
				return key < other.key;
			}
		};

		ankerl::unordered_dense::map<std::string, ActiveShaderInfo> activeShaders;
		/// Shader key per task id, so TrackActiveShader builds each key once. The key embeds feature defines, so it is reset when they may change.
		ankerl::unordered_dense::map<size_t, std::string> activeShaderKeys;
		mutable std::mutex activeShadersMutex;

		void TrackActiveShader(ShaderClass shaderClass, const RE::BSShader& shader, uint32_t descriptor);
		/** @brief Drops cached keys and tracked shaders; call when feature defines may change (cache clear, feature toggle). */
		void ResetActiveShaderTracking();
		void ResetFrameShaderTracking();
		std::vector<ActiveShaderInfo> GetActiveShaders() const;

		HANDLE managementThread = nullptr;

	private:
		struct hlslRecord
		{
			std::string key;
			RE::BSShader::Type type;
			std::uint32_t descriptor;
			SIE::ShaderClass shaderClass;
			std::wstring diskPath;

			bool operator<(const hlslRecord& other) const
			{
				return key < other.key;
			}
		};
		ShaderCache();
		void ManageCompilationSet(std::stop_token stoken);
		void ProcessCompilationSet(std::stop_token stoken, SIE::ShaderCompilationTask task);

		~ShaderCache();

		template <typename ShaderType, typename Deleter = std::default_delete<ShaderType>>
		using ShaderMapArray = std::array<
			ankerl::unordered_dense::map<uint32_t, std::unique_ptr<ShaderType, Deleter>>,
			RE::BSShader::Type::Total>;

		ShaderMapArray<RE::BSGraphics::VertexShader, SShaderCache::VertexShaderDeleter> vertexShaders;
		ShaderMapArray<RE::BSGraphics::PixelShader> pixelShaders;
		ShaderMapArray<RE::BSGraphics::ComputeShader> computeShaders;
		/// Bumped per type by Clear: a compile that started before a clear and whose defines changed since drops its
		/// result instead of inserting a shader built with the old defines.
		std::array<std::atomic<uint32_t>, RE::BSShader::Type::Total> clearGenerations{};
		/** @brief True when a compile that recorded `generation` and claimed `compiledKey` must not be inserted. */
		bool IsStaleCompile(ShaderClass shaderClass, const RE::BSShader& shader, uint32_t descriptor, uint32_t generation, const std::string& compiledKey) const;

		bool isEnabled = true;
		bool isDiskCache = true;
		bool isSkipUnchangedShaders = true;  ///< when true, recompile a disk-cached shader only if its source is newer
		bool isAsync = true;
		bool isDump = false;
		bool hideError = false;
		bool useFileWatcher = false;
		bool recachePending = false;

		std::stop_source ssource;
		std::mutex vertexShadersMutex;
		std::mutex pixelShadersMutex;
		// Bumped under the shader mutexes on every insert, replace and erase; per-thread lookup caches trust an entry only while its epoch matches.
		std::atomic<uint64_t> shaderMapEpoch{ 1 };
		std::mutex computeShadersMutex;
		CompilationSet compilationSet;
		ankerl::unordered_dense::map<std::string, ShaderCacheResult> shaderMap{};
		std::mutex mapMutex;                                                                      // guard for shaderMap
		std::condition_variable mapCV;                                                            // signalled when a Pending entry transitions to Completed/Failed
		ankerl::unordered_dense::map<std::string, system_clock::time_point> modifiedShaderMap{};  // hashmap when a shader source file last modified
		std::mutex modifiedMapMutex;                                                              // guard for modifiedShaderMap
		ankerl::unordered_dense::map<std::string, std::set<hlslRecord>> hlslToShaderMap{};        // hashmap linking specific hlsl files to shader keys in shaderMap
		std::mutex hlslMapMutex;                                                                  // guard for hlslToShaderMap

		// efsw file watcher
		efsw::FileWatcher* fileWatcher = nullptr;
		efsw::WatchID watchID;
		UpdateListener* listener = nullptr;

		std::unique_ptr<ShaderFileDependencyTracker> dependencyTracker;
	};

	// Inherits from the abstract listener class, and implements the the file action handler
	class UpdateListener : public efsw::FileWatchListener
	{
	public:
		UpdateListener(ShaderFileDependencyTracker* deps);
		/**
		 * @brief Updates the shader cache for a specific file path and determines whether to clear the cache.
		 *
		 * This function checks if the given file exists and is a shader file (with the ".hlsl" extension).
		 * It then updates the cache with the modified time for the shader file and marks shaders for recompilation
		 * based on the given path. If a specific shader is not found in the cache, it may trigger a cache clear.
		 *
		 * @param filePath The path of the shader file to update.
		 * @param cache Reference to the shader cache to update.
		 * @param clearCache A boolean flag indicating whether the entire cache should be cleared.
		 * @param fileDone A boolean flag that signals whether the update process is done for the current file.
		 *
		 * @note The function only processes files with an ".hlsl" extension and ignores directories.
		 * It assumes case-insensitive handling for shader types and extensions.
		 *
		 * @return Void. Updates internal state and modifies `clearCache` and `fileDone` by reference.
		 */
		void UpdateCache(const std::filesystem::path& filePath, SIE::ShaderCache* cache, bool& clearCache, bool& retFlag);
		void processQueue();
		void handleFileAction(efsw::WatchID, const std::string& dir, const std::string& filename, efsw::Action action, std::string) override;

	private:
		ShaderFileDependencyTracker* deps;
		struct fileAction
		{
			efsw::WatchID watchID;
			std::string dir;
			std::string filename;
			efsw::Action action;
			std::string oldFilename;
		};
		std::mutex actionMutex;
		std::vector<fileAction> queue{};

	public:
		std::jthread fileWatcherThread;
	};
}
