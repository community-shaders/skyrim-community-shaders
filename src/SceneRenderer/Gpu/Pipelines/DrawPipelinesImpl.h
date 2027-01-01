// DrawPipelines::Impl and helpers shared by the pipeline translation units. Nothing here runs per draw.

#pragma once

// volk must precede every Vulkan header in a translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/Async/EventQueue.h"
#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/Materials.h"
#include "SceneRenderer/Extensions/ProgramFamilies.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Gpu/BuildExecutor.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesRhi.h"
#include "SceneRenderer/Gpu/Pipelines/EngineStates.h"
#include "SceneRenderer/Gpu/Pipelines/FrameSource.h"
#include "SceneRenderer/Gpu/Pipelines/PipelineKeySource.h"
#include "SceneRenderer/Scene/SceneWake.h"
#include "SceneRenderer/Settings/Switches.h"
#include "Utils/SoleOwner.h"

#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "SceneRenderer/Gpu/Pipelines/SpirvReflection.h"
#include "SceneRenderer/Scene/Model/Lookups.h"
#include "SceneRenderer/Shading/EngineShaders.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "SceneRenderer/Shading/VertexInput.h"
#include "ShaderCache.h"

#include <ORGModuleServices/Async/LatestSlot.h>
#include <ORGModuleServices/PipelineRegistry.h>
#include <rhi_helpers.h>

#include "SceneRenderer/Gpu/Pipelines/PipelineCensus.h"
#include "SceneRenderer/Observe/Observation.h"
#include "SceneRenderer/Render/Dropped.h"

namespace SceneRenderer
{
	inline namespace DrawPipelinesDetail
	{
		inline constexpr std::uint32_t kMaxLoggedFailures = 8;

		inline constexpr std::uint32_t kRecordAddressBinding = kDrawPushBinding;
		// The pixel-only registers among these are mapped too.
		inline constexpr std::uint32_t kVertexTextureBinding = kBindingShiftT + kVertexTextureFirst;
		inline constexpr std::uint32_t kVertexTextureCount = kObjectBufferRegister - kVertexTextureFirst + 1;
		inline constexpr std::uint32_t kDescriptorHeapBindings = 1000000;  // DXC's ResourceDescriptorHeap bindings

		inline bool InRange(std::uint32_t a_binding, std::uint32_t a_first, std::uint32_t a_count)
		{
			return a_binding >= a_first && a_binding < a_first + a_count;
		}

		inline const char* KindName(SpirvReflection::BindingKind a_kind)
		{
			switch (a_kind) {
			case SpirvReflection::BindingKind::ConstantBuffer:
				return "constant buffer";
			case SpirvReflection::BindingKind::Texture:
				return "texture";
			case SpirvReflection::BindingKind::Sampler:
				return "sampler";
			case SpirvReflection::BindingKind::StorageBuffer:
				return "storage buffer";
			default:
				return "resource";
			}
		}

		// Every binding a stage declares must be one the layout maps for that stage.
		inline void CheckBindings(const SpirvReflection& a_module, bool a_pixel)
		{
			using Kind = SpirvReflection::BindingKind;
			for (const auto& binding : a_module.bindings) {
				if (binding.binding >= kDescriptorHeapBindings)
					continue;
				// D3D12's bound pass-wide blocks.
				if (binding.kind == Kind::ConstantBuffer && binding.set >= FrameSource::kBoundBlockSpace &&
					binding.set < FrameSource::kBoundBlockSpace + FrameSource::kBoundBlockSpaces && binding.binding < kFrameTableSlots)
					continue;
				// D3D12's bound frame textures.
				if ((binding.kind == Kind::Texture || binding.kind == Kind::StorageBuffer) && binding.set == FrameSource::kBoundTextureSpace &&
					binding.binding < kTextureRegisters)
					continue;
				// The draw's bound rows, which CheckPulledBindings checks.
				if (binding.kind == Kind::ConstantBuffer && a_pixel && binding.set == FrameSource::kBoundRowSpace && binding.binding < FrameSource::kBoundRows)
					continue;
				// DXIL builds declare VS_PerFrame in space1 beside FrameBuffer's b12 (DCLFObjects.hlsli).
				if (binding.kind == Kind::ConstantBuffer && !a_pixel && binding.set == 1 && binding.binding == kPerFrameVertexRegister)
					continue;
				bool mapped = binding.set == 0;
				switch (binding.kind) {
				case Kind::ConstantBuffer:
					mapped = mapped && (InRange(binding.binding, kBindingShiftB, kConstantBufferRegisters) || binding.binding == kRecordAddressBinding ||
										   binding.binding == kFramePushBinding);
					break;
				case Kind::Texture:
				case Kind::StorageBuffer:
					mapped = mapped && (a_pixel ? InRange(binding.binding, kBindingShiftT, kTextureRegisters) :
												  InRange(binding.binding, kVertexTextureBinding, kVertexTextureCount) || Extensions::VertexFrameTexture(binding.binding - kBindingShiftT));
					break;
				case Kind::Sampler:
					mapped = mapped && a_pixel && InRange(binding.binding, kBindingShiftS, kSamplerRegisters);
					break;
				default:
					mapped = false;
					break;
				}
				if (!mapped)
					throw std::runtime_error(fmt::format("{} {} at set {} binding {} is outside the DCLF layout", a_pixel ? "pixel" : "vertex", KindName(binding.kind), binding.set,
						binding.binding));
			}
		}

		// A pulled stage reads its rows itself, so it may declare none of a row's bindings, except where every draw binds its rows (a_boundRows).
		inline void CheckPulledBindings(const SpirvReflection& a_module, bool a_pixel, bool a_boundRows = false)
		{
			CheckBindings(a_module, a_pixel);
			using Kind = SpirvReflection::BindingKind;
			for (const auto& binding : a_module.bindings) {
				if (binding.set == FrameSource::kBoundRowSpace && !a_boundRows)
					throw std::runtime_error("a pulled stage reads bound rows that its pipeline's draws do not bind");
				if (binding.binding >= kDescriptorHeapBindings || binding.set != 0)
					continue;
				const std::uint32_t b = binding.binding - kBindingShiftB, t = binding.binding - kBindingShiftT;
				const bool row = (binding.kind == Kind::ConstantBuffer && (b <= 2 || b == 4)) ||
				                 ((binding.kind == Kind::Texture || binding.kind == Kind::StorageBuffer) && InRange(binding.binding, kBindingShiftT, kTextureRegisters) &&
									 (t < kPixelTextureSlots || Extensions::FeatureTextureSlotOf(t) >= 0)) ||
				                 binding.kind == Kind::Sampler;
				if (row)
					throw std::runtime_error(fmt::format("pulled {} {} at binding {} is a row's", a_pixel ? "pixel" : "vertex", KindName(binding.kind), binding.binding));
			}
		}

		/** @brief Pipeline slots with equal keys share a depth pipeline, bucket and draw call. */
		struct ZPipelineKey
		{
			std::uint64_t vertex = 0, pixel = 0;  // the modules' hashes, pixel 0 without a pixel stage
			std::uint32_t cull = 0, depthWrite = 0, depthFunc = 0;
			std::uint32_t depthBias = 0, depthBiasClamp = 0, slopeScaledDepthBias = 0;  // the floats' bits
			// 1 for terrain group 1, whose bucket has a near-block twin.
			std::uint32_t terrainNear = 0;
			std::uint32_t topology = 0;  // rhi::PrimitiveTopology
			std::uint64_t foliage = 0;   // the foliage ID stages' hash, 0 if not drawn as IDs

			bool operator==(const ZPipelineKey&) const = default;
		};
		static_assert(std::has_unique_object_representations_v<ZPipelineKey>);
		using ZPipelineKeyHash = BytesHash<ZPipelineKey>;

		/** @brief The registers that stages read, a bit each. */
		struct RegisterUsage
		{
			std::uint32_t vertexConstants = 0;
			std::uint32_t pixelConstants = 0;
			std::array<std::uint64_t, kTextureRegisters / 64> textures{};
		};
		inline void AddUsage(const SpirvReflection& a_module, bool a_pixel, RegisterUsage& a_usage)
		{
			using Kind = SpirvReflection::BindingKind;
			for (const auto& binding : a_module.bindings) {
				if (binding.binding >= kDescriptorHeapBindings)
					continue;
				if (binding.binding == kRecordAddressBinding || binding.binding == kFramePushBinding)
					continue;  // push data
				if (binding.set != 0)
					continue;  // D3D12's bound pass-wide blocks
				switch (binding.kind) {
				case Kind::ConstantBuffer:
					(a_pixel ? a_usage.pixelConstants : a_usage.vertexConstants) |= 1u << (binding.binding - kBindingShiftB);
					break;
				case Kind::Texture:
				case Kind::StorageBuffer:
					{
						const std::uint32_t t = binding.binding - kBindingShiftT;
						a_usage.textures[t / 64] |= 1ull << (t % 64);
					}
					break;
				default:
					break;
				}
			}
		}

		inline std::span<const std::string_view> LightingNames(bool a_pixel)
		{
			return a_pixel ? std::span<const std::string_view>(kLightingPSNames) : std::span<const std::string_view>(kLightingVSNames);
		}

		// Every vertex stage pulls its attributes, so the key's vertex layout must hold what the stage needs.
		inline void CheckVertexAttributes(std::uint32_t a_attributes, std::uint64_t a_vertexLayout)
		{
			// Some skinned eye meshes omit TEXCOORD2. DCLFPullFloat reads zero then, as the native input assembler does.
			constexpr std::uint32_t optionalEyeParameter = 1u << 8;
			if (const std::uint32_t missing = a_attributes & ~optionalEyeParameter & ~VertexLayoutAttributes(a_vertexLayout))
				throw std::runtime_error(fmt::format("vertex attributes {:03X} (BSGraphics::Vertex::Attribute bits) are not in the geometry's layout {:016X}", missing,
					a_vertexLayout));
		}
		inline rhi::LayoutBindingRange LayoutRange(std::uint32_t a_binding, std::uint32_t a_count, rhi::ShaderStage a_stage, rhi::LayoutRangeSource a_source, std::size_t a_offset,
			bool a_samplers = false)
		{
			rhi::LayoutBindingRange range{};
			range.set = 0;
			range.binding = a_binding;
			range.count = a_count;
			range.visibility = a_stage;
			range.source = a_source;
			range.recordOffset = static_cast<std::uint32_t>(a_offset);
			range.samplers = a_samplers;
			return range;
		}
		inline rhi::LayoutBindingRange RangeFrom(rhi::LayoutBindingRange a_range, std::uint32_t a_root, std::uint32_t a_word)
		{
			a_range.addressRootIndex = a_root;
			a_range.addressOffset32 = a_word;
			return a_range;
		}
		inline rhi::LayoutBindingRange PushedRange(std::uint32_t a_binding, rhi::ShaderStage a_stage, std::uint32_t a_root, std::uint32_t a_word)
		{
			return RangeFrom(LayoutRange(a_binding, 1, a_stage, rhi::LayoutRangeSource::PushAddress, 0), a_root, a_word);
		}
		inline rhi::LayoutBindingRange FromMaterialRow(rhi::LayoutBindingRange a_range) { return RangeFrom(a_range, 0, kDrawPushMaterialRow); }
		inline rhi::LayoutBindingRange FromFrameRecord(rhi::LayoutBindingRange a_range) { return RangeFrom(a_range, 1, kFramePushRecord); }
		// Pass-wide block a_ordinal: that slot of the table the frame push names.
		inline rhi::LayoutBindingRange FrameBlockRange(std::uint32_t a_set, std::uint32_t a_binding, std::uint32_t a_count, rhi::ShaderStage a_stage, std::uint32_t a_ordinal)
		{
			auto range = RangeFrom(LayoutRange(a_binding, a_count, a_stage, rhi::LayoutRangeSource::PushIndex, a_ordinal), 1, kFramePushBlocks);
			range.set = a_set;
			return range;
		}
		inline rhi::LayoutBindingRange FrameTextureRange()
		{
			auto range = RangeFrom(LayoutRange(0, kTextureRegisters, rhi::ShaderStage::AllGraphics, rhi::LayoutRangeSource::PushIndex, 0), 1, kFramePushTextures);
			range.set = FrameSource::kBoundTextureSpace;
			range.shaderResources = true;
			return range;
		}

		inline rhi::LayoutBindingRange BoundRowsRange()
		{
			auto range = RangeFrom(LayoutRange(0, FrameSource::kBoundRows, rhi::ShaderStage::Pixel, rhi::LayoutRangeSource::PushAddress, 0), 0, kDrawPushBoundRows);
			range.set = FrameSource::kBoundRowSpace;
			return range;
		}

		std::vector<rhi::LayoutBindingRange> MainLayoutRanges(bool a_pulled);
		/** @brief The pulled ranges of the vertex or the pixel stage, for a compute stage built from it. */
		std::vector<rhi::LayoutBindingRange> ComputeLayoutRanges(rhi::ShaderStage a_stage);
		std::vector<rhi::LayoutBindingRange> ShadowLayoutRanges();
	}

	struct DrawPipelines::Impl
	{
		using Entry = PipelineCatalog::ShadowEntry;
		static constexpr std::uint32_t kNone = PipelineCatalog::kNone;
		/** @brief One version of the main set. Recordings keep the version they used, and with it its pipelines. */
		struct SetVersion
		{
			// Null at a free index.
			std::vector<org::services::PipelinePayload> pipelines;
			std::vector<std::uint32_t> zGroupOf, zGroupFirst;
			// The OwnKey pipelines, which have no index. A recording that draws with them holds this version too.
			std::vector<org::services::PipelinePayload> others;
		};
		struct ShadowSetVersion
		{
			std::vector<org::services::PipelinePayload> pipelines;
			std::vector<rhi::PipelineHandle> handles;
			std::vector<std::uint8_t> discards;
		};
		/** @brief The lane's. A version never changes. The next catalog has a new one when the set moved. */
		template <class Version>
		struct Versions
		{
			std::shared_ptr<const Version> current;
			// Catalogs and recordings may still hold these. The lane lets go last, so it is the thread that frees their pipelines.
			std::vector<std::shared_ptr<const Version>> replaced;
			std::uint32_t serial = 0;  // moves with the set
			std::uint32_t published = 0;

			template <class Make>
			const std::shared_ptr<const Version>& Current(Make&& a_make)
			{
				if (published != serial) {
					published = serial;
					if (current)
						replaced.push_back(std::move(current));
					current = a_make();
				}
				return current;
			}
			void FreeUnheld()
			{
				std::erase_if(replaced, [](const std::shared_ptr<const Version>& a_version) { return Util::SoleOwner(a_version); });
			}
		};

		rhi::Device device{};
		rhi::PipelineLayoutPtr layout;
		rhi::PipelineLayoutPtr shadowLayout;
		rhi::PipelineLayoutPtr zLayout;
		// The foliage's compute stages (FoliageVisibility.h). Null without them.
		rhi::PipelineLayoutPtr foliagePoseLayout, foliageLightLayout;
		rhi::CommandSignaturePtr zDrawSignature;
		// With bound rows, the draw's rows and then its arguments. Else null, and zDrawSignature serves.
		rhi::CommandSignaturePtr boundRowsDrawSignature;
		// The draw families' plain draws.
		rhi::CommandSignaturePtr familyDrawSignature;
		// An instance word, then DrawIndexedInstanced's arguments. Only D3D12 below Shader Model 6.8 reads the word.
		rhi::CommandSignaturePtr familyInstanceWordIndexedSignature;
		/** @brief Null if it could not be made. Valid after InstallFeatures. */
		const rhi::CommandSignaturePtr& FamilySignature(Api::DrawFamily a_family) const
		{
			const bool indexed = Extensions::DrawFamilyOf(a_family).program.signature == Api::DrawFamilySignature::InstanceWordDrawIndexedInstanced;
			return indexed ? familyInstanceWordIndexedSignature : familyDrawSignature;
		}
		struct FamilyBuilt
		{
			rhi::PipelinePtr depth;
			std::array<rhi::PipelinePtr, 2> colours;  // the second is null with one colour program
			bool frontCCW = false;
		};
		std::array<std::atomic<bool>, kDrawFamilyLanes> familyUsed{};
		/** @brief The key of a pipeline that is in no set. */
		struct OwnKey
		{
			enum class Kind : std::uint32_t
			{
				Forward,
				DrawFamily,
				Refraction
			};
			Kind kind = Kind::Forward;
			std::uint32_t which = 0;  // the draw family, or 1 for the refraction of line lists
			ForwardPipelineKey forward;
			// The refraction's target.
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
			std::uint32_t writeMask = 0;

			bool operator==(const OwnKey&) const = default;
		};
		rhi::PipelineLayoutHandle ShadowLayout() const { return shadowLayout->GetHandle(); }
		rhi::CommandSignaturePtr shadowDrawSignature;
		rhi::CommandSignaturePtr shadowViewDrawSignature;
		bool supported = false;
		bool d3d12 = false;  // plain draws only
		// D3D12 below Shader Model 6.8: the signatures write the first instance into kDrawPushInstance.
		bool instanceWord = false;
		bool gpuDriven = false;
		bool attempted = false;
		/** @brief Play's unfinished builds, which the load hold waits for. Any thread. */
		static inline std::atomic<std::uint32_t> buildsInFlight{ 0 };
		static inline std::atomic<std::uint32_t> buildsFinished{ 0 };
		/** @brief A pipeline's hot reload registration. */
		struct Live
		{
			org::services::LivePipelineDesc desc;
			std::uint64_t fingerprint = 0;
			std::uint64_t builtFor = 0;  // its program's sources generation
		};
		/** @brief Any thread. Makes a pipeline from its programs. Throws when it can't. */
		using BuildPayload = std::function<org::services::PipelinePayload(const ProgramList&)>;
		/** @brief a_programs are a_ids'. A rebuild makes the pipeline again only when one of them changed or it is forced. */
		static std::shared_ptr<const Live> MakeLive(std::string a_id, const RE::BSShader& a_shader, std::vector<ProgramId> a_ids, const ProgramList& a_programs, BuildPayload a_build);
		/** @brief Lane. Null without a registry. */
		static std::shared_ptr<org::services::LivePipelineSlot> RegisterLive(const std::shared_ptr<const Live>& a_live, const org::services::PipelinePayload& a_payload)
		{
			auto* registry = RenderGraphRuntime::PipelineRegistry();
			return registry ? registry->Register(a_live->desc, a_payload, a_live->fingerprint, a_live->builtFor) : nullptr;
		}

		struct FrameInput;
		struct ShadowRasterState;
		/** @brief A pipeline's line in the key lists (PipelineKeySource.h). */
		struct PipelineLine
		{
			std::string tag;  // empty for a pipeline that is not listed
			PipelineWords words;

			auto operator<=>(const PipelineLine&) const = default;
		};
		/** @brief What a pipeline is built from. Play and the startup step make it from a key and the inputs, and it reads none of the lane's state. */
		struct PipelineSpec
		{
			PipelineLine line;
			std::string id;    // the reload registry's
			std::string what;  // for the log
			const RE::BSShader* shader = nullptr;
			std::vector<ProgramId> programs;  // all of shader
			BuildPayload build;
			std::string error;  // why it cannot be built, else empty
		};
		/** @brief Whether the inputs MainSpec reads are in. */
		bool MainInputsIn(const FrameInput& a_input, const PipelineKey& a_key) const;
		PipelineSpec MainSpec(const FrameInput& a_input, const PipelineKey& a_key) const;
		/** @brief The programs and the build of a DeferredRanges family's key, with one build for all its ranges. It cannot be built if it cannot draw in one of them. */
		void AddDeferred(const FrameInput& a_input, const PipelineKey& a_key, PipelineSpec& a_spec) const;
		PipelineSpec ShadowSpec(const RE::BSShader& a_utility, const ShadowPipelineKey& a_key, const ShadowRasterState& a_state) const;
		/** @brief a_source: Lighting, or the draw family's shader. */
		PipelineSpec ForwardSpec(const RE::BSShader& a_source, const ForwardPipelineKey& a_key, const ForwardTargets& a_targets, bool a_frontCCW) const;
		PipelineSpec FamilySpec(const FrameInput& a_input, const RE::BSShader& a_source, Api::DrawFamily a_family) const;
		PipelineSpec RefractionSpec(const RE::BSShader& a_utility, const OwnKey& a_key, DXGI_FORMAT a_depthFormat, bool a_frontCCW) const;

		// Finished builds, which their callbacks push and the lane drains.
		template <class Key>
		struct Done
		{
			Key key;
			std::string what;
			org::services::LiveBuild build;
			std::shared_ptr<const Live> live;
		};
		struct WarmUpDone
		{
			PipelineLine line;
			org::services::LiveBuild build;
		};
		struct Completions
		{
			RenderGraph::Frame::EventQueue<Done<PipelineKey>, 1024> main;
			RenderGraph::Frame::EventQueue<Done<ShadowPipelineKey>, 1024> shadow;
			RenderGraph::Frame::EventQueue<Done<OwnKey>, 256> own;
			RenderGraph::Frame::EventQueue<WarmUpDone, 1024> warmUps;
			// Requests to the lane.
			RenderGraph::Frame::EventQueue<PipelineKey, 256> warmRequests;
		};
		// Never freed, because a build may complete while the process tears down.
		Completions* completions = new Completions;

		// A shader reload's start and its swap wake the lane.
		Impl()
		{
			if (auto* registry = RenderGraphRuntime::PipelineRegistry())
				registry->AddListener([] { WakePipelineLane(); });
		}

		// Render thread. The lane reads the posted copy.
		struct ShadowRasterState
		{
			float depthBias = 0.0f;
			float depthBiasClamp = 0.0f;
			float slopeScaledDepthBias = 0.0f;
			rhi::CullMode cull = rhi::CullMode::Back;
			bool frontCCW = false;
			// D3D11's DepthClipEnable. Off clamps depth to the viewport's range instead of clipping.
			bool depthClip = true;
			// For a sun cascade with Interior Sun window entries: clips casters sunward of a window pane.
			bool windowClip = false;
			// Only makes an unculled twin's id differ (ShadowTwoSidedTwin). No pipeline is built from it.
			bool twoSidedTwin = false;
			// The occlusion maps' can differ from the shadow maps'.
			DXGI_FORMAT depthFormat = DXGI_FORMAT_UNKNOWN;

			bool operator==(const ShadowRasterState&) const = default;
		};
		std::vector<ShadowRasterState> shadowRasterStates;

		std::uint32_t loggedShadowRasterFailures = 0;
		struct ZPipelines
		{
			rhi::PipelinePtr depth;
			// The focus marks' variant: depth test only, stencil set to the reference.
			rhi::PipelinePtr mark;
			// For MakePicturePipelines.
			StageBinary stage;
			rhi::SubobjRaster raster{};
			DXGI_FORMAT depthFormat = DXGI_FORMAT_UNKNOWN;
		};
		struct Built
		{
			std::array<rhi::PipelinePtr, kVariantCount> pipelines;
			bool discards = false;
			std::shared_ptr<const ZPipelines> z;  // null for a program family's key
			rhi::PipelinePtr pulledColour;
			rhi::PipelinePtr pulledDecalDepth;
			// The foliage visibility path's: the depth pipeline that also writes IDs, and the compute pipelines. All three or none.
			rhi::PipelinePtr foliageIds, foliagePose, foliageLight;
			// A deferred family key's pipeline per range, null where it does not draw.
			std::array<rhi::PipelinePtr, Api::kDeferredRanges> pulledDeferred;
			// Its alternate program's, null where it has none.
			std::array<rhi::PipelinePtr, Api::kDeferredRanges> pulledDeferredAlternate;
			std::array<std::uint8_t, Api::kDeferredRanges> deferredStencil{};
			ZPipelineKey zKey;
			/** @brief The Z key of a program family's pipelines, which no bucket ever takes. */
			void SetFamilyZKey(const PipelineKey& a_key, const ShaderProgram& a_program)
			{
				zKey.vertex = a_program[StageRole::PushedVertex].Hash() ^ ProgramFamilySlotOf(KeyFamily(a_key.rasterFlags)).zSalt;
				zKey.pixel = a_program[StageRole::PushedPixel].Hash();
			}
			std::shared_ptr<const PipelineReflection> reflection;  // null for a shadow pipeline
		};

		/** @brief The engine's state behind a key's RasterStateBits, in RHI terms. */
		struct EngineState
		{
			float depthBias = 0.0f;
			float depthBiasClamp = 0.0f;
			float slopeScaledDepthBias = 0.0f;
			rhi::BlendState blend{};
		};
		// The engine lets alpha-tested draws write every channel and keeps plain opaque from writing RT0's alpha.
		static constexpr std::uint32_t kOpaqueWriteMode = 1, kAlphaTestedWriteMode = 10;
		/** @brief The engine state bits a key's build reads: an opaque key, which has none, reads its write mode's. */
		static std::uint32_t EngineStateBitsOf(const PipelineKey& a_key)
		{
			if (const auto bits = RasterStateBits(a_key.rasterFlags))
				return bits;
			constexpr std::uint32_t kDoAlphaTest = 1u << 20;
			// LOD techniques draw in write mode 1 even when alpha-tested, as the engine's main pass does, so G-buffer alpha keeps what lies beneath.
			const std::uint32_t technique = (a_key.passDescriptor >> 24) & 0x3f;
			const bool lod = technique == 9 || technique == 13 || technique == 15 || technique == 18;
			const std::uint32_t writeMode = (a_key.pixelDescriptor & kDoAlphaTest) && !lod ? kAlphaTestedWriteMode : kOpaqueWriteMode;
			return writeMode << kRasterWriteModeShift;
		}
		/** @brief a_error is empty when it can be built. */
		static EngineState EngineStateOf(const EngineStateTable& a_states, std::uint32_t a_stateBits, std::string& a_error);

		/** @brief A deferred range's state, from the engine's state objects. */
		struct DeferredEngineState
		{
			rhi::BlendState blend{};
			rhi::DepthStencilState depthStencil{};
		};
		struct DeferredTargets
		{
			std::array<rhi::Format, Api::kDeferredRangeTargets> formats{};
			std::uint32_t count = 0;
			bool read = false;  // every target had a format
			bool operator==(const DeferredTargets&) const = default;
		};
		/** @brief a_error is empty when it can be built. */
		static DeferredEngineState DeferredStateOf(const EngineStateTable& a_states, const Api::DeferredRangeState& a_state, std::string& a_error);
		/** @brief Reads what the builds need of the engine and is not in renderInput yet. True on a change. Render thread, or the main thread at startup. */
		bool ReadInputs();
		bool ReadDeferredTargets();

		/** @brief The builds' inputs from the render thread. */
		struct FrameInput
		{
			TargetFormats targets;
			std::shared_ptr<const EngineStateTable> states;
			std::optional<bool> frontCCW;
			RE::BSShader* lighting = nullptr;
			std::array<const void*, Extensions::kProgramFamilies> familySource{};
			RE::BSShader* utility = nullptr;
			DXGI_FORMAT shadowFormat = DXGI_FORMAT_UNKNOWN, occlusionFormat = DXGI_FORMAT_UNKNOWN;
			std::shared_ptr<const std::vector<ShadowRasterState>> shadowStates;
			std::array<ForwardTargets, Extensions::kViewSets> viewTargets{};
			std::array<DeferredTargets, Api::kDeferredRanges> deferredTargets{};
			DXGI_FORMAT refractionFormat = DXGI_FORMAT_UNKNOWN;
			std::uint8_t refractionWriteMask = 0xF;
		};
		org::async::LatestSlot<FrameInput> inputSlot;
		FrameInput renderInput;
		// Any thread sets one (SetFamilyInputs), and the lane takes each change.
		std::array<std::atomic<RE::BSShader*>, kDrawFamilyLanes> drawFamilySource{};
		org::async::LatestSlot<PipelineCatalog> catalogSlot;
		org::async::LatestSlot<std::vector<PipelineKey>> usedSlot;
		org::async::LatestSlot<std::vector<ShadowPipelineKey>> usedShadowSlot;
		std::array<org::async::LatestSlot<std::vector<ForwardPipelineKey>>, 2 * Extensions::kViewSets> usedForwardSlots;  // by view, slots then faces

		/** @brief Render thread. */
		void PostInput()
		{
			inputSlot.Post(std::make_unique<FrameInput>(renderInput));
			WakePipelineLane();
		}

		struct Counters
		{
			std::atomic<std::uint32_t> ready{ 0 }, failed{ 0 };
			void NoteReady() { ready.fetch_add(1, std::memory_order_relaxed); }
			void NoteFailed() { failed.fetch_add(1, std::memory_order_relaxed); }
			Stats::Kind Read() const { return { ready.load(std::memory_order_relaxed), failed.load(std::memory_order_relaxed) }; }
		};
		/** @brief A built pipeline and its hot reload slot. */
		struct LivePipeline
		{
			org::services::PipelinePayload built;  // the version in use
			std::shared_ptr<org::services::LivePipelineSlot> slot;
			/** @brief Takes the version that a reload swapped in, if there is one. */
			bool Adopt()
			{
				if (!slot || slot->Current()->payload == built)
					return false;
				built = slot->Load();
				return true;
			}
		};
		/** @brief A set's pipelines by index. A free index has none. */
		struct PipelineSet
		{
			std::vector<LivePipeline> pipelines;
			std::vector<std::uint32_t> freeIndices;

			std::uint32_t Add(LivePipeline a_pipeline)
			{
				if (freeIndices.empty()) {
					pipelines.push_back(std::move(a_pipeline));
					return static_cast<std::uint32_t>(pipelines.size() - 1);
				}
				const std::uint32_t index = freeIndices.back();
				freeIndices.pop_back();
				pipelines[index] = std::move(a_pipeline);
				return index;
			}
			void Remove(std::uint32_t a_index)
			{
				pipelines[a_index] = {};
				freeIndices.push_back(a_index);
			}
			/** @brief How many pipelines a reload swapped. */
			std::uint32_t Adopt()
			{
				std::uint32_t swapped = 0;
				for (auto& pipeline : pipelines)
					swapped += pipeline.Adopt() ? 1u : 0u;
				return swapped;
			}
			/** @brief Null for a free index. */
			const Built* At(std::size_t a_index) const { return static_cast<const Built*>(pipelines[a_index].built.get()); }
			std::vector<org::services::PipelinePayload> Payloads() const
			{
				std::vector<org::services::PipelinePayload> payloads;
				payloads.reserve(pipelines.size());
				for (const auto& pipeline : pipelines)
					payloads.push_back(pipeline.built);
				return payloads;
			}
		};
		struct OwnEntry : LivePipeline
		{
			bool failed = false;
			bool Built() const { return built != nullptr; }
		};
		template <class Key, class Hash, class E>
		struct PipelineFamily
		{
			ankerl::unordered_dense::map<Key, E, Hash> entries;
			std::uint32_t failedEntries = 0;
			// What the scene uses. An entry is one of these, or failed.
			ankerl::unordered_dense::set<Key, Hash> used;
			// Retried when their program finishes, and when an input changes or a startup build they wait for ends.
			ankerl::unordered_dense::map<ProgramId, std::vector<Key>, ProgramIdHash> programWaiters;
			std::vector<Key> blocked;
			Counters counters;
			bool refusedFull = false;  // Full turned a key away, which waits in blocked

			/** @brief Whether the scene uses a key that has no entry. A parked key may have lost its last user, and the next use asks again. */
			bool Wants(const Key& a_key) const { return used.contains(a_key) && !entries.contains(a_key); }
			bool HasRoom() const { return entries.size() - failedEntries < kMaxPipelines; }
			/** @brief At capacity, counting queued builds: no further pipeline is made, which is a frame error. */
			bool Full()
			{
				if (HasRoom())
					return false;
				refusedFull = true;
				::RenderGraph::Frame::Driver::NoteTapError(::RenderGraph::Frame::Driver::TapError::DrawInputs, ::RenderGraph::Frame::SegmentId::Count,
					fmt::format("the scene needs more than the {} pipelines a set holds; the objects of any other are not drawn", kMaxPipelines));
				return true;
			}
			template <class Request>
			void RetryProgram(const ProgramId& a_program, Request&& a_request)
			{
				const auto waiting = programWaiters.find(a_program);
				if (waiting == programWaiters.end())
					return;
				const auto keys = std::move(waiting->second);
				programWaiters.erase(waiting);
				for (const auto& key : keys)
					a_request(key);
			}
			template <class Request>
			void RetryBlocked(Request&& a_request)
			{
				for (const auto& key : std::exchange(blocked, {}))
					a_request(key);
			}
			template <class Request>
			void RetryRefused(Request&& a_request)
			{
				if (!refusedFull || !HasRoom())
					return;
				refusedFull = false;
				RetryBlocked(a_request);
			}
		};

		/** @brief The lane's state. Only its passes touch it, one at a time, except the counters. */
		struct Lane : PipelineFamily<PipelineKey, PipelineKeyHash, Entry>
		{
			std::shared_ptr<const FrameInput> input;
			std::array<RE::BSShader*, kDrawFamilyLanes> drawFamilySource{};
			std::vector<ProgramId> finishedPrograms;
			Versions<SetVersion> versions;
			PipelineSet set;
			std::uint64_t registryGeneration = 0;
			// Z groups by set index, and each group's first member. An empty group is free.
			std::vector<std::uint32_t> zGroupOf, zGroupFirst;
			std::vector<std::uint32_t> freeZGroups;
			ankerl::unordered_dense::map<ZPipelineKey, std::uint32_t, ZPipelineKeyHash> zGroups;
			// The first use of each key the catalog does not name yet.
			ankerl::unordered_dense::map<PipelineKey, std::chrono::steady_clock::time_point, PipelineKeyHash> usedSince;
			std::atomic<std::uint32_t> resident{ 0 };
			// The scene's waits, from a key's first use to the catalog naming it.
			std::atomic<std::uint32_t> waits{ 0 };
			std::atomic<std::uint64_t> longestWaitMicros{ 0 };
			std::uint64_t revision = 0;
			bool dirty = false;  // publish the catalog at the end of the pass, and wake a scene pass for it
			std::array<Counters, Extensions::kProgramFamilies> programFamilyCounters;
			// Every listed pipeline that was asked for, so only the first build of one that no list had is logged as on demand.
			std::set<PipelineLine> known;
			/** @brief The shadow views' set, for the shadow map format. */
			struct Shadow : PipelineFamily<ShadowPipelineKey, ShadowPipelineKeyHash, Entry>
			{
				Versions<ShadowSetVersion> versions;
				PipelineSet set;
				std::uint32_t releases = 0;
			};
			Shadow shadow;
			/** @brief The pipelines that are in no set. */
			struct Own : PipelineFamily<OwnKey, BytesHash<OwnKey>, OwnEntry>
			{
				Counters forwardCounters;
				std::array<Counters, kDrawFamilyLanes> familyCounters;
				std::vector<OwnKey> lastUsed;
			};
			Own own;
			// Whether a used main key draws with the refraction, and with that of line lists.
			bool refractionUsed = false, refractionLinesUsed = false;
			// The sets last taken from usedForwardSlots.
			std::array<std::vector<ForwardPipelineKey>, 2 * Extensions::kViewSets> usedForward;
		};
		Lane lane;

		/** @brief The startup step's pipelines, posted once. */
		struct WarmUpJob
		{
			std::vector<PipelineSpec> specs;
			std::string sources;             // for the summary
			std::uint32_t otherTargets = 0;  // lines for another session's targets
			std::chrono::steady_clock::time_point started;
		};
		org::async::LatestSlot<WarmUpJob> warmUpSlot;
		/**
		 * @brief Pipelines that are built only to fill the caches, and then destroyed: the startup step's and WarmLighting's (PipelinePrecompile.cpp).
		 * None is in the lane's families. A key that play asks for meanwhile is play's, or waits for its warm-up's end if that runs (WaitsForWarmUp).
		 */
		struct WarmUp
		{
			// Any thread.
			std::atomic<bool> pending{ false };
			std::atomic<std::uint32_t> total{ 0 }, built{ 0 }, failed{ 0 }, leftForPlay{ 0 };
			std::atomic<std::uint32_t> left{ 0 };  // unfinished, of the startup step
			// The stages finished before the step's first request (ShaderPrograms::CountStages).
			static constexpr std::uint32_t kNoStageBase = ~0u;
			std::atomic<std::uint32_t> stageBase{ kNoStageBase };
			std::atomic<bool> ended{ false };
			// Main thread.
			bool started = false;
			// The lane's.
			std::unique_ptr<WarmUpJob> job;  // while the startup step runs
			struct Build
			{
				PipelineSpec spec;
				// Null until its programs are made and it is queued. Set by whoever is first: its worker, which then builds it, or the lane, for play.
				std::shared_ptr<std::atomic<bool>> taken;
				bool awaited = false;  // a key of play waits for it
			};
			std::map<PipelineLine, Build> builds;  // unfinished
			ankerl::unordered_dense::map<ProgramId, std::vector<PipelineLine>, ProgramIdHash> programWaiters;
			std::uint64_t pumpBusyAtStart = 0;  // for the average builds at once
		};
		WarmUp warmUp;
		// Initialize succeeded and DrawPipelines::targets is set. For PrepareStages, which may run on another thread while the setup does both.
		std::atomic<bool> stagesKnown{ false };
		// The same for the session, so no key holds it.
		DXGI_FORMAT taaMaskFormat = DXGI_FORMAT_UNKNOWN;

		/** @brief A deferred range key's has kDeferredPipelineTagPrefix. */
		static std::string MainManifestTag(const PipelineKey& a_key);
		// A manifest line's words hold what a pipeline is built for: the key's words, the target formats and the winding. The decoders return false when malformed.
		/** @brief A deferred range key's line has no targets, since the build reads the session's. */
		static PipelineLine MainManifestLine(const PipelineKey& a_key, const TargetFormats& a_targets, bool a_frontCCW);
		/** @brief Leaves a_targets as they are for a deferred range key. */
		static bool MainFromManifest(std::string_view a_tag, const PipelineWords& a_identity, PipelineKey& a_key, TargetFormats& a_targets, bool& a_frontCCW);
		/** @brief Leaves out the view state id, which is the session's. */
		static PipelineWords ShadowManifestIdentity(const ShadowPipelineKey& a_key, const ShadowRasterState& a_state);
		/** @brief Leaves the key's view state 0. */
		static bool ShadowFromManifest(const PipelineWords& a_identity, ShadowPipelineKey& a_key, ShadowRasterState& a_state);
		static PipelineWords ForwardManifestIdentity(const ForwardPipelineKey& a_key, const ForwardTargets& a_targets, bool a_frontCCW);
		static bool ForwardFromManifest(const PipelineWords& a_identity, ForwardPipelineKey& a_key, ForwardTargets& a_targets, bool& a_frontCCW);
		static std::string DrawFamilyManifestTag(Api::DrawFamily a_family);
		static PipelineWords DrawFamilyManifestIdentity(const TargetFormats& a_targets, bool a_frontCCW);
		static PipelineWords RefractionManifestIdentity(DXGI_FORMAT a_format, DXGI_FORMAT a_depthFormat, std::uint8_t a_writeMask, bool a_frontCCW);
		static std::string_view ProgramFailureReason(const ProgramFailure& a_failure);
		/** @brief Ends the session, since nothing else draws what needs the program. */
		[[noreturn]] static void FailProgram(const ProgramFailure& a_failure);
		/** @brief Lists a built pipeline in the manifest, and takes a failed one's line out. */
		static void NoteBuild(const org::services::LiveBuild& a_build, const PipelineLine& a_line)
		{
			if (a_line.tag.empty())
				return;
			if (a_build.payload)
				PipelineManifest().Record(a_line.tag, a_line.words);
			else
				PipelineManifest().Forget(a_line.tag, a_line.words);
		}
		/** @brief Render thread. a_added is set for a new state, and the caller posts the inputs. */
		std::uint32_t ShadowRasterStateIdOf(const ShadowRasterState& a_state, bool& a_added);
		/** @brief Lane. Starts the posted job's builds. */
		void TakeWarmUpJob();
		/** @brief Lane. False when the pipeline was asked for before. */
		bool AddWarmUp(PipelineSpec a_spec);
		/** @brief Queues a build as BuildKind::Background, or parks it on a program that is not made yet. */
		void StartWarmUp(const PipelineLine& a_line);
		/** @brief After a shader reload, whose programs are new. */
		void RestartWarmUps();
		/** @brief Moves its line from the manifest to the unbuildable list. */
		void FailWarmUp(const PipelineLine& a_line, std::string_view a_why);
		/** @brief True when a key of play waited for one that ended. */
		bool TakeFinishedWarmUps();
		/** @brief Play asks for a pipeline. True while its warm-up runs, since it is built from warm caches after that. A warm-up that does not run yet goes. */
		bool WaitsForWarmUp(const PipelineLine& a_line);
		/** @brief At the end of a pass. */
		void UpdateWarmUp();

		static void DrainLaneThunk();
		void DrainLane();
		/** @brief Lane. A spec's programs in a_programs, or the first that is not made yet. */
		static std::optional<ProgramId> FindPrograms(const PipelineSpec& a_spec, ProgramList& a_programs, ProgramFailure& a_failure);
		/** @brief Requests a key's programs, then its pipeline, or parks it until what it lacks arrives. a_done is the family's queue. */
		template <class Family, class Key, class Queue>
		void Request(Family& a_family, const Key& a_key, PipelineSpec a_spec, Queue& a_done)
		{
			if (WaitsForWarmUp(a_spec.line)) {
				a_family.blocked.push_back(a_key);
				return;
			}
			if (!a_spec.error.empty()) {
				NoteBuild({}, a_spec.line);
				FailKey(a_family, a_key, a_spec.what, a_spec.error);
				return;
			}
			ProgramList programs;
			ProgramFailure failure;
			const auto missing = FindPrograms(a_spec, programs, failure);
			if (failure.failed) {
				// A shader edit that doesn't compile: the next reload asks again (RetryAfterSourcesMoved).
				if (ShaderPrograms::SourcesReloaded())
					return FailKey(a_family, a_key, a_spec.what, ProgramFailureReason(failure));
				FailProgram(failure);
			}
			if (missing) {
				a_family.programWaiters[*missing].push_back(a_key);
				return;
			}
			if (a_family.Full()) {
				a_family.blocked.push_back(a_key);
				return;
			}
			a_family.entries.try_emplace(a_key);
			lane.dirty = true;  // the catalog says that its programs are in
			if (!a_spec.line.tag.empty() && lane.known.insert(a_spec.line).second)
				logger::warn("[DCLF] on-demand pipeline build: {}", a_spec.what);
			auto live = MakeLive(std::move(a_spec.id), *a_spec.shader, std::move(a_spec.programs), programs, a_spec.build);
			buildsInFlight.fetch_add(1, std::memory_order_relaxed);
			auto done = [&a_done, key = a_key, what = std::move(a_spec.what), line = std::move(a_spec.line), live = std::move(live)](org::services::LiveBuild a_built) {
				buildsFinished.fetch_add(1, std::memory_order_relaxed);
				buildsInFlight.fetch_sub(1, std::memory_order_relaxed);
				NoteBuild(a_built, line);
				a_done.Push({ key, what, std::move(a_built), live });
				WakePipelineLane();
			};
			org::services::BuildPipeline(
				BuildSubmitter(), [build = std::move(a_spec.build), programs = std::move(programs)] { return build(programs); }, std::move(done));
		}
		/** @brief Takes the finished builds of a family. a_admit(key, entry, pipeline) gives a pipeline its place. */
		template <class Family, class Queue, class Admit>
		void AdmitFinished(Family& a_family, Queue& a_done, Admit&& a_admit)
		{
			a_done.Drain([&](auto&& a_build) {
				const auto found = a_family.entries.find(a_build.key);
				// Released while building. One used again since builds twice, and the first build in is taken.
				if (found == a_family.entries.end() || found->second.Built() || found->second.failed)
					return;
				if (!a_build.build.payload) {
					// Of shader files from before a reload, which the lane has followed since: nothing but this would ask for the new ones.
					if (a_build.live->builtFor < ShaderPrograms::Get().FollowedSources()) {
						a_family.entries.erase(found);
						lane.dirty = true;
						return TryRequest(a_build.key);
					}
					return FailKey(a_family, a_build.key, a_build.what, a_build.build.error);
				}
				a_admit(a_build.key, found->second, LivePipeline{ a_build.build.payload, RegisterLive(a_build.live, a_build.build.payload) });
				lane.dirty = true;
				a_family.counters.NoteReady();
				if (auto* counters = KindCounters(a_build.key))
					counters->NoteReady();
			});
		}
		/** @brief A key has no pipeline, until a shader reload asks again. */
		template <class Family, class Key>
		void FailKey(Family& a_family, const Key& a_key, std::string_view a_what, std::string_view a_why)
		{
			a_family.entries.try_emplace(a_key).first->second.failed = true;
			++a_family.failedEntries;
			lane.dirty = true;
			// A program family has a log limit of its own, so Lighting's failures cannot use it up.
			auto* const kind = KindCounters(a_key);
			const std::uint32_t before = (kind ? *kind : a_family.counters).Read().failed;
			a_family.counters.NoteFailed();
			if (kind)
				kind->NoteFailed();
			if (before < kMaxLoggedFailures)
				logger::warn("[DCLF] pipeline {} cannot be built, and its objects are not drawn: {}", a_what, a_why);
			NoteDropped("pipelines", "a pipeline cannot be built", a_what);
		}
		/** @brief The counters of a key's program family, draw family or views, null for none. */
		Counters* KindCounters(const PipelineKey& a_key);
		Counters* KindCounters(const ShadowPipelineKey&) { return nullptr; }
		Counters* KindCounters(const OwnKey& a_key);
		/** @brief Each asks for a key the scene uses, unless it has an entry. */
		void TryRequest(const PipelineKey& a_key);
		void TryRequest(const ShadowPipelineKey& a_key);
		void TryRequest(const OwnKey& a_key);
		/** @brief Calls a_visit(family) for the main, shadow and other pipelines. */
		template <class Visit>
		void ForEachFamily(Visit&& a_visit)
		{
			a_visit(lane);
			a_visit(lane.shadow);
			a_visit(lane.own);
		}
		/** @brief Requests every parked or failed key again. */
		void RetryAfterSourcesMoved();
		/** @brief Takes the payloads a reload swapped in, of every kind, and publishes the changed sets and the catalog. */
		void AdoptLivePipelines();
		void IndexMainBuilt(std::uint32_t a_index);
		void ReindexMainSet();
		void AdmitLane();
		/** @brief Requests the keys the scene newly uses and drops the entries of those it no longer uses. a_release(entry) is for a built one. */
		template <class Key, class Hash, class E, class Release>
		void TakeUsed(PipelineFamily<Key, Hash, E>& a_family, const std::vector<Key>& a_used, Release&& a_release);
		void TakeUsedKeys();
		void TakeUsedShadowKeys();
		void TakeUsedOwnKeys();
		void TakeWarmRequests();
		/** @brief True when a draw family's shader changed. */
		bool TakeDrawFamilySources();
		/** @brief The last scene user of a main pipeline left. Older set versions keep it until their holders retire. */
		void ReleaseIndex(std::uint32_t a_index);
		void AdmitShadow();
		void AdmitOwn();
		void PublishCatalog();
		static std::string DescribeKey(const PipelineKey& a_key)
		{
			const auto family = KeyFamily(a_key.rasterFlags);
			return fmt::format("VS {:08X} PS {:08X} pass {:08X} ({}), raster {:X}, vertex layout {:016X}, runtime VS {:08X} PS {:08X}", a_key.vertexDescriptor,
				a_key.pixelDescriptor, a_key.passDescriptor,
				family != Api::ProgramFamily::Count ? std::string_view(Extensions::ProgramFamilyOf(family).keyName) : LightingTechniqueName((a_key.passDescriptor >> 24) & 0x3f),
				a_key.rasterFlags, a_key.vertexLayout, a_key.runtimeVertex, a_key.runtimePixel);
		}
		static std::string DescribeKey(const ShadowPipelineKey& a_key)
		{
			return fmt::format("shadow technique {:08X}, raster {:X}, vertex layout {:016X}, view state {}", a_key.technique, a_key.rasterFlags, a_key.vertexLayout, a_key.viewState);
		}
		static std::string DescribeKey(const ForwardPipelineKey& a_key)
		{
			return fmt::format("forward VS {:08X} PS {:08X} flags {:X}", a_key.vertexDescriptor, a_key.pixelDescriptor, a_key.flags);
		}

		bool Initialize();

		bool CreateLayout(std::span<const rhi::LayoutBindingRange> a_ranges, const rhi::PushConstantRangeDesc (&a_push)[2], rhi::PipelineLayoutPtr& a_out,
			std::string_view a_what);
		bool CreateDrawSignatures();
		bool CreateFoliageLayouts(std::span<const rhi::LayoutBindingRange> a_d3d12);

		/** @brief A pipeline description without vertex input. Create throws on failure. */
		struct PipelineDesc
		{
			PipelineDesc(rhi::PipelineLayoutHandle a_layout, std::span<const std::byte> a_vertex, std::span<const std::byte> a_pixel, DXGI_FORMAT a_depthFormat) :
				depthFormat{ rhi::helpers::ToRHI(a_depthFormat) }
			{
				blend.bs.numAttachments = 0;
				SetStages(a_layout, a_vertex, a_pixel);
			}
			/** @brief Replaces the layout and the stages and keeps the state. */
			void SetStages(rhi::PipelineLayoutHandle a_layout, std::span<const std::byte> a_vertex, std::span<const std::byte> a_pixel)
			{
				layout.layout = a_layout;
				vertex = { rhi::ShaderStage::Vertex, { a_vertex.data(), static_cast<std::uint32_t>(a_vertex.size()) }, "main" };
				pixel = { rhi::ShaderStage::Pixel, { a_pixel.data(), static_cast<std::uint32_t>(a_pixel.size()) }, "main" };
				hasPixel = !a_pixel.empty();
				// AMD's Vulkan driver runs pixel shaders in waves of 64. The large lighting shaders need nearly every register and branch a
				// lot, and run faster in waves of 32: fewer lanes wait on a branch only some take, and small triangles leave fewer empty.
				// Small shaders (depth, shadows, effects) run faster in waves of 64.
				if (a_pixel.size() >= kWave32PixelBytes)
					pixel.preferredWaveSize = 32;
			}
			static constexpr std::size_t kWave32PixelBytes = 128 * 1024;
			rhi::SubobjLayout layout;
			rhi::SubobjShader vertex, pixel;
			bool hasPixel = false;
			rhi::SubobjRaster raster{};
			rhi::SubobjDepth depth{};
			rhi::SubobjBlend blend{};
			rhi::SubobjRTVs targets{};
			rhi::SubobjDSV depthFormat;
			rhi::SubobjInputLayout input{};
			rhi::PrimitiveTopology topology = rhi::PrimitiveTopology::TriangleList;

			void Lines(bool a_lines) { topology = a_lines ? rhi::PrimitiveTopology::LineList : rhi::PrimitiveTopology::TriangleList; }
			void Colour(DXGI_FORMAT a_format)
			{
				targets.rt.formats[targets.rt.count++] = rhi::helpers::ToRHI(a_format);
				blend.bs.numAttachments = targets.rt.count;
			}
			void Colours(const TargetFormats& a_targets)
			{
				for (std::uint32_t i = 0; i < a_targets.colorCount; ++i)
					Colour(a_targets.colors[i]);
			}
			/** @brief The main colour and the TAA mask. The engine blends the mask as the colour and leaves its alpha. a_mask: whether the draw writes it. */
			void ForwardColours(const TargetFormats& a_targets, bool a_mask)
			{
				Colour(a_targets.colors[0]);
				Colour(DrawPipelines::Get().impl->taaMaskFormat);
				auto& mask = blend.bs.attachments[1];
				mask = blend.bs.attachments[0];
				mask.enable = a_mask && mask.enable;
				mask.writeMask = static_cast<rhi::ColorWriteEnable>(a_mask ? 0x7 : 0);
			}
			/** @brief A target the pixel stage has no output for keeps its contents. a_outputs: SpirvReflection::outputLocations. */
			void KeepUnwritten(std::uint32_t a_outputs)
			{
				for (std::uint32_t i = 0; i < targets.rt.count; ++i)
					if (!((a_outputs >> i) & 1u)) {
						blend.bs.attachments[i].enable = false;
						blend.bs.attachments[i].writeMask = static_cast<rhi::ColorWriteEnable>(0);
					}
			}
			/** @brief The raster state of a main key. Decals draw with the engine's bias. */
			void MainRaster(const PipelineKey& a_key, const EngineState& a_state, bool a_frontCCW)
			{
				Lines(RasterLines(a_key.rasterFlags));
				raster.rs.cull = (a_key.rasterFlags & kRasterTwoSided) ? rhi::CullMode::None : rhi::CullMode::Back;
				raster.rs.frontCCW = a_frontCCW;
				if (a_key.rasterFlags & kRasterDecalNudge) {
					raster.rs.depthBias = a_state.depthBias;
					raster.rs.depthBiasClamp = a_state.depthBiasClamp;
					raster.rs.slopeScaledDepthBias = a_state.slopeScaledDepthBias;
				}
			}
			/** @brief The depth state of a forward key's colour draw. */
			void ForwardDepth(std::uint32_t a_rasterFlags)
			{
				const bool test = (a_rasterFlags & kRasterForwardDepthTest) != 0, write = (a_rasterFlags & kRasterForwardDepthWrite) != 0;
				depth.ds.depthWrite = write;
				depth.ds.depthEnable = test || write;
				depth.ds.depthFunc = test ? rhi::CompareOp::LessEqual : rhi::CompareOp::Always;
			}
			void Create(rhi::Device a_device, rhi::PipelinePtr& a_out, std::string_view a_what) const
			{
				const rhi::SubobjPrimitiveTopology list{ topology };
				const rhi::PipelineStreamItem items[] = {
					rhi::Make(layout),
					rhi::Make(vertex),
					rhi::Make(raster),
					rhi::Make(depth),
					rhi::Make(blend),
					rhi::Make(targets),
					rhi::Make(depthFormat),
					rhi::Make(list),
					rhi::Make(input),
					rhi::Make(pixel),
				};
				// DXVK_PIPELINE_STATS logs statistics under this name.
				const std::string label = fmt::format("DCLF {}", a_what);
				rhi::vulkan::set_pipeline_statistics_label(label.c_str());
				const auto result = a_device.CreatePipeline(items, static_cast<std::uint32_t>(std::size(items)) - (hasPixel ? 0u : 1u), a_out);
				rhi::vulkan::set_pipeline_statistics_label(nullptr);
				{
					PipelineCensus::PipelineNote note;
					note.name = label;
					if (result == rhi::Result::Ok && a_out) {
						const auto handle = a_out->GetHandle();
						note.handle = (std::uint64_t(handle.index) << 32) | handle.generation;
					}
					note.vertex = { static_cast<const std::byte*>(vertex.bytecode.data), vertex.bytecode.size };
					if (hasPixel)
						note.pixel = { static_cast<const std::byte*>(pixel.bytecode.data), pixel.bytecode.size };
					note.depthEnable = depth.ds.depthEnable;
					note.depthWrite = depth.ds.depthEnable && depth.ds.depthWrite;
					note.stencilWrite = depth.ds.stencilEnable && depth.ds.stencilWriteMask != 0;
					note.depthFunc = static_cast<std::uint32_t>(depth.ds.depthFunc);
					note.alphaToCoverage = blend.bs.alphaToCoverage;
					note.targets = targets.rt.count;
					PipelineCensus::Census().NotePipeline(note);
				}
				if (result != rhi::Result::Ok)
					throw std::runtime_error(fmt::format("CreatePipeline ({}) failed ({})", a_what, static_cast<int>(result)));
			}
		};

		/** @brief A depth pipeline and one colour pipeline per colour program. */
		static org::services::PipelinePayload BuildDrawFamily(rhi::Device a_device, rhi::PipelineLayoutHandle a_zLayout, const ShaderProgram& a_program,
			std::uint8_t a_colours, bool a_visibility, TargetFormats a_targets, rhi::BlendState a_blend, bool a_frontCCW, std::string_view a_label);

		/** @brief Draws to kREFRACTION_NORMALS alone with depth LESS_EQUAL and no writes (AE 106599). No culling: the pixel stage drops one-sided back faces. */
		static org::services::PipelinePayload BuildRefraction(rhi::Device a_device, rhi::PipelineLayoutHandle a_layout, const ShaderProgram& a_program,
			DXGI_FORMAT a_format, DXGI_FORMAT a_depthFormat, std::uint8_t a_writeMask, bool a_frontCCW, bool a_lines);

		/** @brief A second target, for first-person motion vectors, is written unblended, since those members are opaque. */
		static org::services::PipelinePayload BuildForward(rhi::Device a_device, rhi::PipelineLayoutHandle a_zLayout, const ShaderProgram& a_program,
			ForwardTargets a_targets, rhi::CullMode a_cull, bool a_frontCCW, bool a_lines);

		/** @brief Whether a forward key's draws write the TAA mask, as the engine's do. Effect's second output holds motion vectors, not the mask. */
		static bool WritesTaaMask(std::uint32_t a_rasterFlags, const SpirvReflection& a_pixel)
		{
			return !(a_rasterFlags & kRasterEffect) && !RasterBlockOutHost(a_rasterFlags) && ((a_pixel.outputLocations >> 1) & 1u);
		}
		/** @brief A forward or decal key's pipelines. */
		static org::services::PipelinePayload BuildForwardOrDecal(rhi::Device a_device, rhi::PipelineLayoutHandle a_layout, rhi::PipelineLayoutHandle a_zLayout,
			const PipelineKey& a_key, const ShaderProgram& a_program, const TargetFormats& a_targets, const EngineState& a_state, bool a_frontCCW);
		/** @brief a_key's Z-prepass pipelines, shared with every live build of the same key. Throws on failure. */
		static std::shared_ptr<const ZPipelines> ZPipelinesOf(rhi::Device a_device, const ZPipelineKey& a_key, const PipelineDesc& a_depth, const StageBinary& a_stage,
			DXGI_FORMAT a_depthFormat, const std::string& a_name);
		/** @brief The pipelines of a key drawn as foliage IDs. Throws on failure. */
		static void BuildFoliage(rhi::Device a_device, const ShaderProgram& a_program, const PipelineDesc& a_depth, const std::string& a_keyName, Built& a_built);
		/** @brief a_colour in the Z-prepass layout with the pulled stages, for plain draws. Throws on failure. */
		static void BuildPulledColour(rhi::Device a_device, rhi::PipelineLayoutHandle a_zLayout, const StageBinary& a_vertex, const StageBinary& a_pixel,
			const PipelineDesc& a_colour, std::string_view a_name, rhi::PipelinePtr& a_out);

		static org::services::PipelinePayload Build(rhi::Device a_device, rhi::PipelineLayoutHandle a_layout, rhi::PipelineLayoutHandle a_zLayout, PipelineKey a_key,
			const ShaderProgram& a_program, TargetFormats a_targets, EngineState a_state, bool a_frontCCW);

		struct DeferredRangeBuild
		{
			bool drawn = false;
			// Places in the build's ProgramList, 0 for the key's own.
			std::uint32_t program = 0;
			std::uint32_t alternate = 0;  // 0 without one
			DeferredEngineState state;
			DeferredTargets targets;
			bool twoSided = true;
		};
		/** @brief A pipeline per range the key draws in, and one per alternate program. Throws when one cannot be built, so the key draws nothing. */
		static org::services::PipelinePayload BuildDeferred(rhi::Device a_device, rhi::PipelineLayoutHandle a_zLayout, const PipelineKey& a_key, const ProgramList& a_programs,
			const std::array<DeferredRangeBuild, Api::kDeferredRanges>& a_ranges, DXGI_FORMAT a_depthFormat, bool a_frontCCW);

		/** @brief Depth only, LESS with writes. Two-sided casters are not culled, as in the engine's Utility pass. */
		static org::services::PipelinePayload BuildShadow(rhi::Device a_device, rhi::PipelineLayoutHandle a_layout, ShadowPipelineKey a_key,
			const ShaderProgram& a_program, ShadowRasterState a_state);
	};
}
