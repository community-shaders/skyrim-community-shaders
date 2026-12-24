// DrawPipelines::Impl and helpers shared by the pipeline translation units. Nothing here runs per draw.

#pragma once

// volk must precede every Vulkan header in a translation unit.
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <rhi_interop_vulkan.h>

#include "SceneRenderer/Gpu/BuildExecutor.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesRhi.h"
#include "SceneRenderer/Gpu/Pipelines/EngineStates.h"
#include "SceneRenderer/Gpu/Pipelines/FrameSource.h"
#include "SceneRenderer/Gpu/Pipelines/PipelineKeySource.h"
#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/Materials.h"
#include "SceneRenderer/Extensions/ProgramFamilies.h"
#include "SceneRenderer/Extensions/Views.h"
#include "RenderGraph/Async/EventQueue.h"
#include "RenderGraph/Async/LatestSlot.h"
#include "SceneRenderer/Scene/SceneWake.h"
#include "SceneRenderer/Settings/Switches.h"

#include "SceneRenderer/Gpu/Pipelines/DxilStages.h"
#include "SceneRenderer/Gpu/Pipelines/SpirvReflection.h"
#include "SceneRenderer/Scene/Model/Lookups.h"
#include "SceneRenderer/Shading/EngineShaders.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "SceneRenderer/Shading/VertexInput.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "ShaderCache.h"

#include <Tracy/Tracy.hpp>

#include <ORGModuleServices/Async/PublishedValue.h>
#include <ORGModuleServices/PipelineRegistry.h>
#include <rhi_helpers.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include "SceneRenderer/Observe/Observation.h"
#include "SceneRenderer/Observe/ParityCounter.h"
#include "SceneRenderer/Observe/Policy.h"
#include "SceneRenderer/Gpu/Pipelines/PipelineCensus.h"

namespace SceneRenderer
{
	// Inline so the names stay unqualified without sharing DCLF's linkage names.
	inline namespace DrawPipelinesDetail
	{
		/**
		 * @brief Whether a fragment program defeats early depth testing by discarding or writing depth, sample mask or memory.
		 * Such shadow pipelines go in the discarding class, drawn after the others.
		 */
		inline bool FragmentDefersDepth(std::span<const std::byte> a_spirv)
		{
			if (DxilStages::IsDxil(a_spirv))
				return DxilStages::Fragment(a_spirv).defersDepth;
			const std::size_t words = a_spirv.size() / 4;
			if (words < 5)
				return true;
			auto word = [&](std::size_t i) {
				std::uint32_t w;
				std::memcpy(&w, a_spirv.data() + i * 4, 4);
				return w;
			};
			constexpr std::uint32_t kOpDecorate = 71, kOpMemberDecorate = 72, kOpImageWrite = 99, kOpAtomicFirst = 227, kOpAtomicLast = 242,
									kOpKill = 252, kOpTerminateInvocation = 4416, kOpDemoteToHelperInvocation = 5380, kDecorationBuiltIn = 11,
									kBuiltInSampleMask = 20, kBuiltInFragDepth = 22;
			auto depthOrMask = [](std::uint32_t a_builtIn) { return a_builtIn == kBuiltInFragDepth || a_builtIn == kBuiltInSampleMask; };
			for (std::size_t i = 5; i < words;) {
				const std::uint32_t first = word(i);
				const std::uint32_t count = first >> 16, op = first & 0xFFFF;
				if (count == 0 || i + count > words)
					return true;
				if (op == kOpKill || op == kOpTerminateInvocation || op == kOpDemoteToHelperInvocation || op == kOpImageWrite ||
					(op >= kOpAtomicFirst && op <= kOpAtomicLast))
					return true;
				if (op == kOpDecorate && count >= 4 && word(i + 2) == kDecorationBuiltIn && depthOrMask(word(i + 3)))
					return true;
				if (op == kOpMemberDecorate && count >= 5 && word(i + 3) == kDecorationBuiltIn && depthOrMask(word(i + 4)))
					return true;
				i += count;
			}
			return false;
		}

		/** @brief Which of FragDepth and SampleMask a fragment program writes, for its state class. */
		inline void FragmentExports(std::span<const std::byte> a_spirv, bool& a_depth, bool& a_sampleMask)
		{
			a_depth = a_sampleMask = false;
			if (DxilStages::IsDxil(a_spirv)) {
				const auto facts = DxilStages::Fragment(a_spirv);
				a_depth = facts.exportsDepth;
				a_sampleMask = facts.exportsSampleMask;
				return;
			}
			const std::size_t words = a_spirv.size() / 4;
			auto word = [&](std::size_t i) {
				std::uint32_t w;
				std::memcpy(&w, a_spirv.data() + i * 4, 4);
				return w;
			};
			constexpr std::uint32_t kOpDecorate = 71, kOpMemberDecorate = 72, kDecorationBuiltIn = 11, kBuiltInSampleMask = 20, kBuiltInFragDepth = 22;
			for (std::size_t i = 5; i < words;) {
				const std::uint32_t first = word(i);
				const std::uint32_t count = first >> 16, op = first & 0xFFFF;
				if (count == 0 || i + count > words)
					return;
				std::uint32_t builtIn = ~0u;
				if (op == kOpDecorate && count >= 4 && word(i + 2) == kDecorationBuiltIn)
					builtIn = word(i + 3);
				else if (op == kOpMemberDecorate && count >= 5 && word(i + 3) == kDecorationBuiltIn)
					builtIn = word(i + 4);
				a_depth = a_depth || builtIn == kBuiltInFragDepth;
				a_sampleMask = a_sampleMask || builtIn == kBuiltInSampleMask;
				i += count;
			}
		}
		inline constexpr std::uint32_t kMaxLoggedFailures = 8;

		// Register classes as shifted by the SPIR-V builds, set 0.
		inline constexpr std::uint32_t kRecordAddressBinding = kDrawPushBinding;
		// The vertex stage may declare t99 to t127. The pixel-only registers inside the run are mapped too.
		inline constexpr std::uint32_t kObjectBufferBinding = kBindingShiftT + kObjectBufferRegister;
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
				// D3D12's bound pass-wide blocks (FrameSource boundBlocks): register(b<ordinal>, space9 or space10).
				if (binding.kind == Kind::ConstantBuffer && binding.set >= FrameSource::kBoundBlockSpace &&
					binding.set < FrameSource::kBoundBlockSpace + FrameSource::kBoundBlockSpaces && binding.binding < kFrameBlocks)
					continue;
				// DXIL builds declare VS_PerFrame at register(b12, space1) beside FrameBuffer's b12 (DCLFObjects.hlsli): the same block.
				if (binding.kind == Kind::ConstantBuffer && !a_pixel && binding.set == 1 && binding.binding == kPerFrameVertexRegister)
					continue;
				bool mapped = binding.set == 0;
				switch (binding.kind) {
				case Kind::ConstantBuffer:
					// The two push blocks, the draw's (b190) and the pass's (b191).
					mapped = mapped && (InRange(binding.binding, kBindingShiftB, kConstantBufferRegisters) || binding.binding == kRecordAddressBinding ||
										   binding.binding == kFramePushBinding);
					break;
				case Kind::Texture:
				case Kind::StorageBuffer:
					// The pixel stage maps the whole t range, the vertex stage the object-buffer run and the frame textures registered for it.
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

		// A pulled stage reads its rows itself, so it may declare none of a row's bindings. The Z-prepass layout leaves them out.
		inline void CheckPulledBindings(const SpirvReflection& a_module, bool a_pixel)
		{
			CheckBindings(a_module, a_pixel);
			using Kind = SpirvReflection::BindingKind;
			for (const auto& binding : a_module.bindings) {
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

		/**
		 * @brief Identity of a Z-prepass pipeline. Slots with equal keys share a depth pipeline, bucket and draw call.
		 * There is no pixel stage unless it defers the depth test for the alpha test.
		 */
		struct ZPipelineKey
		{
			std::uint64_t vertex = 0, pixel = 0;  // wyhash of the modules, pixel 0 without a pixel stage
			std::uint32_t vertexBytes = 0, pixelBytes = 0;
			std::uint32_t cull = 0, depthWrite = 0, depthFunc = 0;
			std::uint32_t depthBias = 0, depthBiasClamp = 0, slopeScaledDepthBias = 0;  // the floats' bits
			// 1 for terrain group 1, whose bucket has a near-block twin. It holds no other slot.
			std::uint32_t terrainNear = 0, padding = 0;

			bool operator==(const ZPipelineKey&) const = default;
		};
		static_assert(std::has_unique_object_representations_v<ZPipelineKey>);
		struct ZPipelineKeyHash
		{
			using is_avalanching = void;
			std::uint64_t operator()(const ZPipelineKey& a_key) const noexcept { return ankerl::unordered_dense::detail::wyhash::hash(&a_key, sizeof(a_key)); }
		};

		inline void AddUsage(const SpirvReflection& a_module, bool a_pixel, RegisterUsage& a_usage)
		{
			using Kind = SpirvReflection::BindingKind;
			for (const auto& binding : a_module.bindings) {
				if (binding.binding >= kDescriptorHeapBindings)
					continue;
				if (binding.binding == kRecordAddressBinding || binding.binding == kFramePushBinding)
					continue;  // push data, not a DrawBindings entry
				if (binding.set != 0)
					continue;  // D3D12's bound pass-wide blocks: the layout's table, not a DrawBindings entry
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
				case Kind::Sampler:
					a_usage.samplers |= 1u << (binding.binding - kBindingShiftS);
					break;
				default:
					break;
				}
			}
		}

		// Named as ShaderCache's GetVariableIndices matches them.
		inline constexpr std::string_view kLightingVSNames[] = { "World", "PreviousWorld", "EyePosition", "LandBlendParams", "TreeParams", "WindTimers", "TextureProj",
			"IndexScale", "WorldMapOverlayParameters", "LeftEyeCenter", "RightEyeCenter", "TexcoordOffset", "HighDetailRange", "FogParam", "FogNearColor", "FogFarColor",
			"Bones" };
		inline constexpr std::string_view kLightingPSNames[] = { "NumLightNumShadowLight", "PointLightPosition", "PointLightColor", "DirLightDirection", "DirLightColor",
			"DirectionalAmbient", "AmbientSpecularTintAndFresnelPower", "MaterialData", "EmitColor", "AlphaTestRef", "ShadowLightMaskSelect", "VPOSOffset",
			"ProjectedUVParams", "ProjectedUVParams2", "ProjectedUVParams3", "SplitDistance", "SSRParams", "WorldMapOverlayParametersPS", "AmbientColor", "FogColor",
			"ColourOutputClamp", "EnvmapData", "ParallaxOccData", "TintColor", "LODTexParams", "SpecularColor", "SparkleParams", "MultiLayerParallaxData",
			"LightingEffectParams", "IBLParams", "LandscapeTexture1to4IsSnow", "LandscapeTexture5to6IsSnow", "LandscapeTexture1to4IsSpecPower",
			"LandscapeTexture5to6IsSpecPower", "SnowRimLightParameters", "CharacterLightParams", "PBRFlags", "PBRParams1", "LandscapeTexture2PBRParams",
			"LandscapeTexture3PBRParams", "LandscapeTexture4PBRParams", "LandscapeTexture5PBRParams", "LandscapeTexture6PBRParams", "PBRParams2",
			"LandscapeTexture1GlintParameters", "LandscapeTexture2GlintParameters", "LandscapeTexture3GlintParameters", "LandscapeTexture4GlintParameters",
			"LandscapeTexture5GlintParameters", "LandscapeTexture6GlintParameters", "MaterialObjectRGBScale" };
		static_assert(std::size(kLightingVSNames) == kLightingVSVariables && std::size(kLightingPSNames) == kLightingPSVariables);

		inline std::span<const std::string_view> LightingNames(bool a_pixel)
		{
			return a_pixel ? std::span<const std::string_view>(kLightingPSNames) : std::span<const std::string_view>(kLightingVSNames);
		}

		// No DCLF pipeline has vertex input, which an execution set would otherwise have to share. Every vertex stage pulls its attributes,
		// so a key's vertex layout must hold the inputs its vertex stage needs.
		inline void CheckVertexAttributes(std::uint32_t a_attributes, std::uint64_t a_vertexLayout)
		{
			// Some skinned eye meshes omit TEXCOORD2. The native input assembler supplies zero, and DCLFPullFloat does the same.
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
		// A range whose record or pushed address is at a_word of push range a_root.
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
		// Pass-wide block a_ordinal's constant buffer at a_binding: the slot a_ordinal past the table's first, the frame push word
		// kFramePushBlocks (FrameBlockViews::TableBase). A bound constant buffer where the backend has one (D3D12: a descriptor table).
		inline rhi::LayoutBindingRange FrameBlockRange(std::uint32_t a_set, std::uint32_t a_binding, std::uint32_t a_count, rhi::ShaderStage a_stage, std::uint32_t a_ordinal)
		{
			auto range = RangeFrom(LayoutRange(a_binding, a_count, a_stage, rhi::LayoutRangeSource::PushIndex, a_ordinal), 1, kFramePushBlocks);
			range.set = a_set;
			return range;
		}

		std::vector<rhi::LayoutBindingRange> MainLayoutRanges(bool a_pulled);
		std::vector<rhi::LayoutBindingRange> ShadowLayoutRanges();

		struct KeyDifference
		{
			std::uint32_t bits = 0;
			std::string fields;
			void Field(const char* a_name, std::uint64_t a_from, std::uint64_t a_to)
			{
				if (a_from == a_to)
					return;
				bits += static_cast<std::uint32_t>(std::popcount(a_from ^ a_to));
				fields += fmt::format("{}{} {:X} -> {:X} (bits {:X})", fields.empty() ? "" : ", ", a_name, a_from, a_to, a_from ^ a_to);
			}
		};

		/**
		 * @brief Everything of one variant's pipeline but its shader modules. An execution set's pipelines must agree on all of it
		 * (VK_EXT_device_generated_commands), so this keys a state class.
		 */
		struct PipelineStateDesc
		{
			rhi::RasterState raster{};
			rhi::DepthStencilState depth{};
			rhi::BlendState blend{};
			rhi::RenderTargets targets{};
			rhi::Format depthFormat = rhi::Format::Unknown;
			rhi::PrimitiveTopology topology = rhi::PrimitiveTopology::TriangleList;
			rhi::PipelineFlags flags = rhi::PipelineFlags_None;
			std::uint32_t outputLocations = 0;
			bool hasPixel = false, exportsDepth = false, exportsSampleMask = false, defersDepth = false;
		};
		/** @brief A state class's key, both variants' state, since a set index selects the same entry in both variants' sets. */
		struct StateClassKey
		{
			std::array<PipelineStateDesc, kVariantCount> variants{};
		};

		/**
		 * @brief Each field of a_state as SameState compares them. Blend attachments are expanded as the Vulkan backend does
		 * (rhi_vulkan.cpp), and floats compare by bits.
		 */
		template <class Field>
		void StateFields(const PipelineStateDesc& a_state, Field&& a_field)
		{
			const auto& r = a_state.raster;
			a_field("fill", static_cast<std::uint64_t>(r.fill));
			a_field("cull", static_cast<std::uint64_t>(r.cull));
			a_field("frontCCW", r.frontCCW);
			a_field("depthBias", std::bit_cast<std::uint32_t>(r.depthBias));
			a_field("depthBiasClamp", std::bit_cast<std::uint32_t>(r.depthBiasClamp));
			a_field("slopeScaledDepthBias", std::bit_cast<std::uint32_t>(r.slopeScaledDepthBias));
			a_field("conservative", r.conservative);
			a_field("depthEnable", a_state.depth.depthEnable);
			a_field("depthWrite", a_state.depth.depthWrite);
			a_field("depthFunc", static_cast<std::uint64_t>(a_state.depth.depthFunc));
			const auto& b = a_state.blend;
			a_field("alphaToCoverage", b.alphaToCoverage);
			a_field("independentBlend", b.independentBlend);
			const std::uint32_t attachments = std::min<std::uint32_t>(std::max(a_state.targets.count, b.numAttachments), 8);
			a_field("blend attachments", attachments);
			for (std::uint32_t i = 0; i < attachments; ++i) {
				const auto& a = b.attachments[std::min(i, b.numAttachments ? b.numAttachments - 1 : 0u)];
				a_field("blend enable", (std::uint64_t(i) << 32) | (a.enable ? 1u : 0u));
				a_field("blend colour", (std::uint64_t(i) << 32) | (std::uint64_t(a.srcColor) << 16) | (std::uint64_t(a.dstColor) << 8) | std::uint64_t(a.colorOp));
				a_field("blend alpha", (std::uint64_t(i) << 32) | (std::uint64_t(a.srcAlpha) << 16) | (std::uint64_t(a.dstAlpha) << 8) | std::uint64_t(a.alphaOp));
				a_field("write mask", (std::uint64_t(i) << 32) | static_cast<std::uint64_t>(a.writeMask));
			}
			a_field("targets", a_state.targets.count);
			for (std::uint32_t i = 0; i < a_state.targets.count && i < 8; ++i)
				a_field("target format", (std::uint64_t(i) << 32) | static_cast<std::uint64_t>(a_state.targets.formats[i]));
			a_field("depth format", static_cast<std::uint64_t>(a_state.depthFormat));
			a_field("topology", static_cast<std::uint64_t>(a_state.topology));
			a_field("flags", static_cast<std::uint64_t>(a_state.flags));
			a_field("output locations", a_state.outputLocations);
			a_field("pixel stage", a_state.hasPixel);
			a_field("FragDepth", a_state.exportsDepth);
			a_field("SampleMask", a_state.exportsSampleMask);
			a_field("defers depth", a_state.defersDepth);
		}

		/** @brief Whether two keys are one state class. a_fields gets the differing fields, for the set class parity. */
		inline bool SameState(const StateClassKey& a_left, const StateClassKey& a_right, KeyDifference* a_fields = nullptr)
		{
			bool same = true;
			for (std::uint32_t v = 0; v < kVariantCount; ++v) {
				std::vector<std::pair<const char*, std::uint64_t>> left, right;
				StateFields(a_left.variants[v], [&](const char* a_name, std::uint64_t a_value) { left.emplace_back(a_name, a_value); });
				StateFields(a_right.variants[v], [&](const char* a_name, std::uint64_t a_value) { right.emplace_back(a_name, a_value); });
				// Names by their text. They are string literals, and each StateFields instantiation may hold its own copy of them
				// (a build without string pooling, /Od), so comparing their pointers made every pipeline a state class of its own.
				const auto sameValue = [](const auto& a_a, const auto& a_b) {
					return std::string_view(a_a.first) == std::string_view(a_b.first) && a_a.second == a_b.second;
				};
				if (std::ranges::equal(left, right, sameValue))
					continue;
				same = false;
				if (!a_fields)
					break;
				const std::size_t common = std::min(left.size(), right.size());
				for (std::size_t f = 0; f < common; ++f)
					if (!sameValue(left[f], right[f]))
						a_fields->Field(fmt::format("{}: {}", v == kDepthVariant ? "depth" : "colour", left[f].first).c_str(), left[f].second, right[f].second);
				if (left.size() != right.size())
					a_fields->Field(v == kDepthVariant ? "depth: fields" : "colour: fields", left.size(), right.size());
			}
			return same;
		}
		struct StateClassHash
		{
			using is_avalanching = void;
			std::uint64_t operator()(const StateClassKey& a_key) const noexcept
			{
				std::uint64_t hash = 0xcbf29ce484222325ull;
				for (const auto& variant : a_key.variants)
					StateFields(variant, [&](const char*, std::uint64_t a_value) { hash = ankerl::unordered_dense::detail::wyhash::mix(hash ^ a_value, 0x9E3779B97F4A7C15ull); });
				return hash;
			}
		};
		struct StateClassEqual
		{
			bool operator()(const StateClassKey& a_left, const StateClassKey& a_right) const { return SameState(a_left, a_right); }
		};
	}

	struct DrawPipelines::Impl
	{
		struct Entry
		{
			std::uint32_t index = kNotReady;  // handed out once a published set version holds the pipeline
			std::uint32_t slot = kNotReady;
			bool failed = false;
		};
		/** @brief A class position whose pipeline left (Lane::classMembers), and a free index's or free group's Z group. */
		static constexpr std::uint32_t kFreeMember = ~0u;
		static constexpr std::uint32_t kNoZGroup = ~0u;
		/** @brief A RequestShadow key, with the casters' key and occlusion view for the warnings. */
		struct ShadowRequest
		{
			ShadowPipelineKey viewKey{};
			ShadowPipelineKey casterKey{};
			std::uint32_t occlusion = ~0u;
		};

		/**
		 * @brief One version of the state classes' execution sets and signatures. New pipelines are written only into a version nothing
		 * references, at indices it never held, then published. Recordings keep the version they used, so a set is never written while
		 * in use (VUID-VkGeneratedCommandsInfoEXT-preprocessSize-11071, VUID-VkWriteIndirectExecutionSetPipelineEXT-index-11029).
		 */
		struct SetVersion
		{
			/** @brief A state class's sets, one per variant with the same index in both, and their signatures. */
			struct ClassSets
			{
				std::array<rhi::IndirectPipelineSetPtr, kVariantCount> sets;
				std::array<rhi::CommandSignaturePtr, kVariantCount> signatures;
				std::array<std::vector<rhi::PipelineHandle>, kVariantCount> written;
				std::array<std::uint32_t, kVariantCount> capacity{};
				// The pipeline each set was created with. The set may outlive it as a member, so the set keeps it.
				std::array<org::services::PipelinePayload, kVariantCount> initial;
				std::uint32_t applied = 0;  // positions in the class, free ones included
			};
			std::vector<ClassSets> classes;
			// By set index: class << kSetClassShift | index in the class. kNoSetClass for a free index.
			std::vector<std::uint32_t> classOf;
			// Held while a recording holds the version. Null at a free index.
			std::vector<org::services::PipelinePayload> pipelines;
			// kNoZGroup for a free index, and for a free group's first.
			std::vector<std::uint32_t> zGroupOf, zGroupFirst;
			std::uint32_t applied = 0;  // the lane's set serial it was brought up to
		};
		// The shadow views' pipelines, versioned the same way.
		struct ShadowSetVersion
		{
			std::vector<org::services::PipelinePayload> pipelines;
			std::vector<std::uint64_t> layouts;
			std::vector<std::uint8_t> discards;
			std::uint32_t applied = 0;
		};
		// As many versions as are held at once. A new one is made when none is free, so a new pipeline never waits for a recording.
		// ORG's recording reuse can hold a version while a recording may be resubmitted.
		template <class Version>
		struct Versions
		{
			std::vector<std::shared_ptr<Version>> owned;
			org::async::PublishedValue<Version> published;
			// Previous generations' versions, dropped once nothing holds them.
			std::vector<std::shared_ptr<Version>> retired;
			std::uint32_t handedOut = 0;  // pipelines whose Entry::index is set
			bool failureLogged = false;

			void Retire()
			{
				for (auto& version : owned)
					if (version)
						retired.push_back(std::move(version));
				owned.clear();
				published.Publish(nullptr);
				handedOut = 0;
			}

			enum class PublishResult
			{
				Current,
				Published,
				Waiting,  // every other version is still held, so admissions wait
				Failed,
			};

			/** @brief Brings an unreferenced version up to a_admitted and publishes it. */
			template <class Apply>
			PublishResult Publish(std::uint32_t a_admitted, Apply&& a_apply)
			{
				// Lets go of the references to replaced versions that no reader can still be loading.
				published.Collect();
				std::erase_if(retired, [](const std::shared_ptr<Version>& a_version) { return a_version.use_count() == 1; });
				const auto current = published.Load();
				if (current && current->applied == a_admitted)
					return PublishResult::Current;
				auto free = std::ranges::find_if(owned, [&](const std::shared_ptr<Version>& a_version) {
					return !a_version || (a_version != current && a_version.use_count() == 1);
				});
				if (free == owned.end())
					free = owned.insert(owned.end(), nullptr);
				{
					auto& version = *free;
					// Every other owner has let go, so whatever a recording did with it happened before this.
					std::atomic_thread_fence(std::memory_order_acquire);
					if (!version)
						version = std::make_shared<Version>();
					if (!a_apply(*version)) {
						// Start over, since what it holds may be partial.
						version.reset();
						return PublishResult::Failed;
					}
					version->applied = a_admitted;
					published.Publish(version);
					// A version nobody holds lets go of its pipelines until it is used again, so a released pipeline does not outlive
					// every recording that drew with it. Its reuse assigns them anew.
					for (auto& other : owned)
						if (other && other != version && other.use_count() == 1)
							other->pipelines = {};
					return PublishResult::Published;
				}
			}
		};

		rhi::Device device{};
		rhi::PipelineLayoutPtr layout;
		rhi::PipelineLayoutPtr shadowLayout;
		rhi::PipelineLayoutPtr zLayout;
		rhi::CommandSignaturePtr zDrawSignature;
		// Draw families' signatures. Their pipelines belong to the lane.
		std::array<rhi::CommandSignaturePtr, kDrawFamilyLanes> familySignatures;
		// A 20-byte record, an instance word then DrawInstanced's arguments. D3D12 below Shader Model 6.8 reads both, else only the draw.
		rhi::CommandSignaturePtr familyInstanceWordSignature;
		// A 24-byte record, an instance word then DrawIndexedInstanced's arguments, read as familyInstanceWordSignature is.
		rhi::CommandSignaturePtr familyInstanceWordIndexedSignature;
		/** @brief a_family's draw signature, or null if it could not be made. Valid after InstallFeatures. */
		const rhi::CommandSignaturePtr& FamilySignature(Api::DrawFamily a_family) const
		{
			switch (Extensions::DrawFamilyOf(a_family).contribution.program.signature) {
			case Api::DrawFamilySignature::InstanceWordDrawInstanced:
				return familyInstanceWordSignature;
			case Api::DrawFamilySignature::InstanceWordDrawIndexedInstanced:
				return familyInstanceWordIndexedSignature;
			default:
				return familySignatures[static_cast<std::size_t>(a_family)];
			}
		}
		struct FamilyBuilt
		{
			rhi::PipelinePtr depth;
			std::array<rhi::PipelinePtr, 2> colours;  // the second is null with one colour program
			bool frontCCW = false;
		};
		// Render thread. Each is asked of the lane only once.
		std::array<std::atomic<bool>, kDrawFamilyLanes> familyAsked{};  // native's game half asks (the draw families' decision)
		bool refractionAsked = false;
		ankerl::unordered_dense::set<ForwardPipelineKey, ForwardPipelineKeyHash> forwardAsked;
		rhi::PipelineLayoutHandle ShadowLayout() const { return shadowLayout->GetHandle(); }
		// The refraction's plain indirect draw. With instanceWord the instance word comes first.
		rhi::CommandSignaturePtr shadowDrawSignature;
		rhi::CommandSignaturePtr shadowViewDrawSignature;
		bool supported = false;
		bool d3d12 = false;  // layouts of root constants alone, plain draws only
		// D3D12 below Shader Model 6.8: the plain draws' signatures write the first instance into kDrawPushInstance (Backend::D3D12InstanceWord).
		bool instanceWord = false;
		bool deviceGenerated = false;
		bool gpuDriven = false;
		bool attempted = false;
		/** @brief A build's result: the pipeline, or why it failed. */
		struct Artifact
		{
			org::services::PipelinePayload payload;
			std::string error;
			explicit operator bool() const noexcept { return payload != nullptr; }
		};
		/**
		 * @brief Builds a pipeline once on DCLF's build pool. a_done gets the result on the thread that built it. Nothing waits for it.
		 * With a_background the build queues behind every other build, and a_background can promote it once play asks for it.
		 */
		template <class Done>
		static void RequestBuild(std::function<org::services::PipelinePayload()> a_build, Done a_done, std::shared_ptr<BackgroundBuild> a_background = {})
		{
			buildsInFlight.fetch_add(1, std::memory_order_relaxed);
			auto submit = a_background ? BackgroundSubmitter(std::move(a_background)) : BuildSubmitter();
			org::services::BuildPipeline(submit, std::move(a_build), [a_done = std::move(a_done)](org::services::LiveBuild a_built) {
				buildsInFlight.fetch_sub(1, std::memory_order_relaxed);
				a_done(Artifact{ std::move(a_built.payload), std::move(a_built.error) });
			});
		}
		/** @brief Builds RequestBuild started that have not finished, so the load hold waits for them. Any thread. */
		static inline std::atomic<std::uint32_t> buildsInFlight{ 0 };
		/** @brief A pipeline's hot reload registration: how to rebuild it and the program it is built from now. */
		struct Live
		{
			org::services::LivePipelineDesc desc;
			std::uint64_t fingerprint = 0;
			std::uint64_t builtFor = 0;  // its program's sources generation
		};
		/** @brief A program kind's hot reload registration. A rebuild runs on DCLF's build pool only when the program changed or is forced. */
		template <class P, class RebuildProgram, class BuildPayload>
		static std::shared_ptr<const Live> MakeLive(std::string a_id, std::string a_source, const P& a_program, RebuildProgram a_rebuildProgram, BuildPayload a_build)
		{
			auto live = std::make_shared<Live>();
			live->desc.id = std::move(a_id);
			live->desc.sources = { std::move(a_source) };
			live->desc.rebuild = [a_rebuildProgram, a_build](const org::services::LiveRebuildRequest& a_request, org::services::LiveRebuildDone a_done) {
				a_rebuildProgram([a_request, a_build, a_done = std::move(a_done)](std::shared_ptr<const P> a_rebuilt, std::string a_error) {
					if (!a_rebuilt)
						return a_done({ .error = std::move(a_error) });
					const std::uint64_t fingerprint = a_rebuilt->fingerprint;
					if (fingerprint == a_request.fingerprint && !a_request.force)
						return a_done({ .fingerprint = fingerprint });
					// The program's last compile may have completed on any thread.
					auto task = [a_rebuilt, a_build, a_done, fingerprint] {
						try {
							a_done({ .payload = a_build(*a_rebuilt), .fingerprint = fingerprint });
						} catch (const std::exception& e) {
							a_done({ .error = e.what() });
						}
					};
					if (!BuildSubmitter()(task))
						task();
				});
			};
			live->fingerprint = a_program.fingerprint;
			live->builtFor = a_program.sourcesGeneration;
			return live;
		}
		/** @brief The lane. A newly admitted pipeline's registry slot, or null without a registry. */
		static std::shared_ptr<org::services::LivePipelineSlot> RegisterLive(const std::shared_ptr<const Live>& a_live, const org::services::PipelinePayload& a_payload)
		{
			auto* registry = RenderGraphRuntime::PipelineRegistry();
			if (!a_live || !registry)
				return {};
			return registry->Register(a_live->desc, a_payload, a_live->fingerprint, a_live->builtFor);
		}

		// Build completions. Each callback pushes its artifact and wakes the lane, which drains them.
		// A completion from before a target or format change is dropped by its generation.
		struct MainDone
		{
			PipelineKey key;
			std::uint32_t generation = 0;
			Artifact artifact;
			std::shared_ptr<const Live> live;
		};
		struct ShadowDone
		{
			ShadowPipelineKey key;
			std::uint32_t generation = 0;
			Artifact artifact;
			std::shared_ptr<const Live> live;
		};
		struct FamilyDone
		{
			std::uint32_t generation = 0;
			Artifact artifact;
			std::shared_ptr<const Live> live;
		};
		struct ForwardDone
		{
			ForwardPipelineKey key;
			std::uint32_t generation = 0;
			Artifact artifact;
			std::shared_ptr<const Live> live;
		};
		struct RefractionDone
		{
			std::uint32_t generation = 0;  // Refraction::generation at its request
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;  // the refraction normals format it was built for
			Artifact artifact;
			std::shared_ptr<const Live> live;
		};
		struct Completions
		{
			RenderGraph::Frame::EventQueue<MainDone, 1024> main;
			RenderGraph::Frame::EventQueue<ShadowDone, 1024> shadow;
			std::array<RenderGraph::Frame::EventQueue<FamilyDone, 16>, kDrawFamilyLanes> family;
			RenderGraph::Frame::EventQueue<ForwardDone, 256> forward;
			RenderGraph::Frame::EventQueue<RefractionDone, 16> refraction;
			// Requests to the lane, and the lane's engine-state requests back to the render thread.
			RenderGraph::Frame::EventQueue<PipelineKey, 256> warmRequests;
			RenderGraph::Frame::EventQueue<std::shared_ptr<PipelineCodeRequest>, 8> codeRequests;
			RenderGraph::Frame::EventQueue<ShadowRequest, 1024> shadowRequests;
			RenderGraph::Frame::EventQueue<ForwardPipelineKey, 256> forwardRequests;
			std::array<std::atomic<bool>, kDrawFamilyLanes> familyRequest{};
			std::atomic<bool> refractionRequest{ false };
			RenderGraph::Frame::EventQueue<std::uint32_t, 64> stateRequests;
			RenderGraph::Frame::EventQueue<std::uint64_t, 64> deferredStateRequests;
		};
		// Never freed, because a build may complete while the process tears down.
		Completions* completions = new Completions;

		// Builds run on DCLF's preparation pool. A shader reload's start and its swap wake the lane.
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
			// A sun cascade's while it has Interior Sun window entries: its pipelines clip casters sunward of a window pane
			// (kShadowWindowCasterTechnique).
			bool windowClip = false;
			// Only names an unculled twin's id (ShadowTwoSidedTwin). No pipeline is built from such a state, so no manifest line has one.
			bool twoSidedTwin = false;

			bool operator==(const ShadowRasterState&) const = default;
		};
		std::vector<ShadowRasterState> shadowRasterStates;

		/** @brief Render thread. The engine's FrontCounterClockwise, read once. Every entry and every CS cascade copy has the same winding. */
		std::optional<bool> EngineFrontCCW()
		{
			if (!engineFrontCCW) {
				if (auto* state = EngineRasterStates()[0][1][0][0]) {
					D3D11_RASTERIZER_DESC desc{};
					state->GetDesc(&desc);
					engineFrontCCW = desc.FrontCounterClockwise != FALSE;
					logger::info("[DCLF] engine rasterizer winding: front face {}", *engineFrontCCW ? "counter-clockwise" : "clockwise");
				}
			}
			return engineFrontCCW;
		}
		std::optional<bool> engineFrontCCW;
		std::uint32_t loggedShadowRasterFailures = 0;
		struct Built
		{
			std::array<rhi::PipelinePtr, kVariantCount> pipelines;
			// Per variant. The Z-prepass pixel stage reads far less than the colour one.
			std::array<RegisterUsage, kVariantCount> usage;
			bool discards = false;
			// Shared by equal Z keys.
			rhi::PipelinePtr pulledDepth;
			// pulledDepth's focus mark variant: depth test only, stencil set to the reference (IndirectState::zMarkPipelines).
			rhi::PipelinePtr pulledMark;
			// What MakePicturePipelines needs to build a variant of pulledDepth.
			StageBinary pulledDepthStage;
			rhi::SubobjRaster pulledDepthRaster{};
			DXGI_FORMAT depthFormat = DXGI_FORMAT_UNKNOWN;
			// Null when the pulled stages would not build. That range then draws device-generated.
			rhi::PipelinePtr pulledColour;
			rhi::PipelinePtr pulledDecalDepth;
			// A deferred family key's plain pipeline per deferred range, null where it does not draw. Its family's build makes them.
			std::array<rhi::PipelinePtr, Api::kDeferredRanges> pulledDeferred;
			// The pipeline of its alternate program in each range (DeferredRangeContribution::alternateKey), null where it has none of its own.
			std::array<rhi::PipelinePtr, Api::kDeferredRanges> pulledDeferredAlternate;
			// Its stencil reference in each range (DeferredDrawsOf).
			std::array<std::uint8_t, Api::kDeferredRanges> deferredStencil{};
			// A DeferredRanges key's: only pulledDeferred is drawn, so it has no state class and no set pipelines.
			bool deferredOnly = false;
			ZPipelineKey zKey;
			std::shared_ptr<const ConstantTables> tables;
			// Not the pulled depth pipeline's state, which plain draws bind.
			StateClassKey stateClass;
		};

		/** @brief The engine's state behind a key's RasterStateBits, read once and kept in RHI terms so builds never touch D3D11. */
		struct EngineState
		{
			float depthBias = 0.0f;
			float depthBiasClamp = 0.0f;
			float slopeScaledDepthBias = 0.0f;
			rhi::BlendState blend{};
			bool valid = false;  // false if a state object was missing or the RHI cannot express it
			// An opaque key takes only the engine's blend write masks. Depth and bias stay the opaque pass's.
			bool blendOnly = false;
		};
		// As the engine draws them, alpha-tested writes every channel (mode 10). Plain opaque leaves RT0's alpha alone (mode 1),
		// so a shader alpha below 1 never reaches the G-buffer.
		static constexpr std::uint32_t kOpaqueWriteMode = 1, kAlphaTestedWriteMode = 10;
		/**
		 * @brief The engine state bits a key's build reads. An opaque key (no state bits) reads its write mode's state and takes
		 * only the blend, which a_blendOnly reports.
		 */
		static std::uint32_t EngineStateBitsOf(const PipelineKey& a_key, bool& a_blendOnly)
		{
			if (const auto bits = RasterStateBits(a_key.rasterFlags)) {
				a_blendOnly = false;
				return bits;
			}
			constexpr std::uint32_t kDoAlphaTest = 1u << 20;
			// LOD techniques (9, 13, 15, 18) draw in write mode 1 even when alpha-tested, as the engine's main pass does, so G-buffer alpha keeps what lies beneath.
			const std::uint32_t technique = (a_key.passDescriptor >> 24) & 0x3f;
			const bool lod = technique == 9 || technique == 13 || technique == 15 || technique == 18;
			const std::uint32_t writeMode = (a_key.pixelDescriptor & kDoAlphaTest) && !lod ? kAlphaTestedWriteMode : kOpaqueWriteMode;
			a_blendOnly = true;
			return writeMode << kRasterWriteModeShift;
		}
		ankerl::unordered_dense::map<std::uint32_t, EngineState> engineStates;
		std::uint32_t loggedStateFailures = 0;

		static bool ToRHI(D3D11_BLEND a_factor, rhi::BlendFactor& a_out);
		static bool ToRHI(D3D11_BLEND_OP a_op, rhi::BlendOp& a_out);

		EngineState ReadEngineState(std::uint32_t a_stateBits, std::string& a_error);

		/** @brief A deferred range's state as the engine's state objects describe it, read once on the render thread. */
		struct DeferredEngineState
		{
			rhi::BlendState blend{};
			rhi::DepthStencilState depthStencil{};
			bool valid = false;  // false when an object was missing, the RHI cannot express it, or its stencil write mask is not the wanted one
		};
		/** @brief A deferred range's colour targets' formats, read from its registration's targets on the render thread. */
		struct DeferredTargets
		{
			std::array<rhi::Format, Api::kDeferredRangeTargets> formats{};
			std::uint32_t count = 0;
			bool read = false;  // every target had a format
			bool operator==(const DeferredTargets&) const = default;
		};
		/** @brief A DeferredRangeState as a map key. */
		static std::uint64_t PackDeferredState(const Api::DeferredRangeState& a_state);
		static Api::DeferredRangeState UnpackDeferredState(std::uint64_t a_packed);
		/** @brief Render thread. The engine's state objects at a_state's indices, in RHI terms. */
		static DeferredEngineState ReadDeferredState(const Api::DeferredRangeState& a_state, std::string& a_error);
		ankerl::unordered_dense::map<std::uint64_t, DeferredEngineState> deferredEngineStates;
		std::vector<std::uint64_t> pendingDeferredStates;  // asked for by the lane, read at the next capture
		/** @brief Render thread, from CaptureEngineStates. Reads asked deferred states and the ranges' target formats. True when the input changed. */
		bool CaptureDeferredInputs();

		/** @brief What the builds need that only the render thread can read. Posted whole, latest wins. */
		struct FrameInput
		{
			TargetFormats targets;
			// Every state asked for, valid or not.
			std::shared_ptr<const ankerl::unordered_dense::map<std::uint32_t, EngineState>> states;
			std::optional<bool> frontCCW;
			RE::BSShader* lighting = nullptr;
			std::array<const void*, Extensions::kProgramFamilies> familySource{};
			RE::BSShader* utility = nullptr;
			DXGI_FORMAT shadowFormat = DXGI_FORMAT_UNKNOWN;
			std::shared_ptr<const std::vector<ShadowRasterState>> shadowStates;
			std::array<ForwardTargets, Extensions::kViewSets> viewTargets{};
			// Every deferred state asked for, valid or not, and each range's target formats.
			std::shared_ptr<const ankerl::unordered_dense::map<std::uint64_t, DeferredEngineState>> deferredStates;
			std::array<DeferredTargets, Api::kDeferredRanges> deferredTargets{};
			RE::BSShader* refractionUtility = nullptr;
			DXGI_FORMAT refractionFormat = DXGI_FORMAT_UNKNOWN;
			std::uint8_t refractionWriteMask = 0xF;
		};
		::RenderGraph::Frame::LatestSlot<FrameInput, ::RenderGraph::Frame::WholeValue> inputSlot;
		FrameInput renderInput;
		// The draw families' engine shaders. Any thread sets one (SetFamilyInputs), and the lane takes each when it changes.
		std::array<std::atomic<RE::BSShader*>, kDrawFamilyLanes> drawFamilySource{};
		std::vector<std::uint32_t> pendingStateBits;  // asked for by the lane but not readable until the deferred pass
		::RenderGraph::Frame::LatestSlot<PipelineCatalog, ::RenderGraph::Frame::WholeValue> catalogSlot;
		// The scene lane's newest used keys (DrawPipelines::PostUsedKeys). Latest wins: the lane diffs it against the last it took.
		::RenderGraph::Frame::LatestSlot<UsedPipelineKeys, ::RenderGraph::Frame::WholeValue> usedSlot;

		/** @brief Render thread. Posts the current frame inputs and wakes the lane. */
		void PostInput(const DrawPipelines& a_owner)
		{
			renderInput.targets = a_owner.targets;
			inputSlot.Post(std::make_unique<FrameInput>(renderInput));
			WakePipelineLane();
		}

		struct FamilyCounters
		{
			std::atomic<std::uint32_t> requested{ 0 }, ready{ 0 }, failed{ 0 }, setPublishes{ 0 }, setWaits{ 0 }, zPipelines{ 0 }, zDepthOnly{ 0 };
			void Zero()
			{
				for (auto* counter : { &requested, &ready, &failed, &zPipelines, &zDepthOnly })
					counter->store(0, std::memory_order_relaxed);
			}
		};
		/** @brief A forward pipeline: built, queued, or failed for good this generation. */
		struct ForwardEntry
		{
			org::services::PipelinePayload built;
			std::shared_ptr<org::services::LivePipelineSlot> slot;
			bool requested = false;
			bool failed = false;
		};
		/**
		 * @brief One keyed family of the lane's pipelines. A change of what they are built for starts a new generation.
		 * Queued builds still finish, and their completions are dropped.
		 */
		template <class Key, class Hash, class E, class Asked>
		struct PipelineFamily
		{
			std::uint32_t generation = 0;
			ankerl::unordered_dense::map<Key, E, Hash> entries;
			std::uint32_t failedEntries = 0;
			Asked asked;
			// Keys waiting on their program are retried when it finishes. Keys waiting on an input are retried when it changes.
			ankerl::unordered_dense::map<std::uint64_t, std::vector<Key>> programWaiters;
			std::vector<Key> blocked;
			std::uint32_t loggedFailures = 0;
			// Each program family logs its own failures, so Lighting's cannot use up the log for a family's.
			std::array<std::uint32_t, Extensions::kProgramFamilies> familyLoggedFailures{};
			FamilyCounters counters;
			bool refusedFull = false;  // Full turned a key away, which waits in blocked

			bool HasRoom() const { return entries.size() - failedEntries < kMaxPipelines; }
			/** @brief At capacity, counting queued builds: no pipeline of another key is made, which is a frame error. */
			bool Full()
			{
				if (HasRoom())
					return false;
				refusedFull = true;
				::RenderGraph::Frame::Driver::NoteTapError(::RenderGraph::Frame::Driver::TapError::DrawInputs, ::RenderGraph::Frame::SegmentId::Count,
					fmt::format("the scene needs more than the {} pipelines a set holds; the objects of any other are not drawn", kMaxPipelines));
				return true;
			}
			/** @brief a_key's program can never be made, so its objects stay native. */
			void FailForGood(const Key& a_key)
			{
				entries.try_emplace(a_key).first->second.failed = true;
				++failedEntries;
			}
			template <class Request>
			void RetryProgram(std::uint64_t a_program, Request&& a_request)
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
			/** @brief Retries the keys Full turned away, once a key left. */
			template <class Request>
			void RetryRefused(Request&& a_request)
			{
				if (!refusedFull || !HasRoom())
					return;
				refusedFull = false;
				RetryBlocked(a_request);
			}
			void StartOver()
			{
				refusedFull = false;
				entries.clear();
				failedEntries = 0;
				++generation;
				counters.Zero();
				// Every key is requested again once the new inputs are in.
				programWaiters.clear();
				blocked.clear();
				for (const auto& request : asked) {
					if constexpr (requires { request.first; })
						blocked.push_back(request.first);
					else
						blocked.push_back(request);
				}
			}
		};

		/** @brief The lane's state. Only its passes touch it, one at a time on the coordinator, except the report's counters. */
		struct Lane : PipelineFamily<PipelineKey, PipelineKeyHash, Entry, ankerl::unordered_dense::map<PipelineKey, std::uint32_t, PipelineKeyHash>>
		{
			std::shared_ptr<const FrameInput> input;
			std::array<RE::BSShader*, kDrawFamilyLanes> drawFamilySource{};  // Impl::drawFamilySource as last taken
			ankerl::unordered_dense::set<std::uint32_t> statesAsked;
			// Each main key's build, kept for RequestCode while CS_INTEL_GPU_CAPTURE is on.
			ankerl::unordered_dense::map<PipelineKey, std::function<org::services::PipelinePayload()>, PipelineKeyHash> codeBuilds;
			ankerl::unordered_dense::set<std::uint64_t> deferredStatesAsked;
			ShaderPrograms::Finished finishedPrograms;
			Versions<SetVersion> versions;
			// By set index, admitted and not necessarily published. A released key's index is null and listed free for the next.
			std::vector<org::services::PipelinePayload> setPipelines;
			std::vector<std::shared_ptr<org::services::LivePipelineSlot>> setSlots;
			std::vector<std::uint32_t> freeIndices;
			// Moves with every admission and release, so a set version brought up to it holds exactly the lane's set.
			std::uint32_t setSerial = 0;
			std::uint64_t registryGeneration = 0;
			// Z groups by set index, each group's first member, member count and key. A group whose members all left is free.
			std::vector<std::uint32_t> zGroupOf, zGroupFirst, zGroupMembers;
			std::vector<ZPipelineKey> zGroupKeys;
			std::vector<std::uint32_t> freeZGroups;
			ankerl::unordered_dense::map<ZPipelineKey, std::uint32_t, ZPipelineKeyHash> zGroups;
			std::vector<std::array<RegisterUsage, kVariantCount>> usage;
			std::vector<std::shared_ptr<const ConstantTables>> constantTables;
			// State classes in admission order, each pipeline's class word, and each class's members by position, kFreeMember where
			// one left. A new member takes a free position first, so a class's sets grow only with its live members.
			std::vector<std::uint32_t> classOf;
			std::vector<std::vector<std::uint32_t>> classMembers;
			std::vector<std::vector<std::uint32_t>> classFree;
			ankerl::unordered_dense::map<StateClassKey, std::uint32_t, StateClassHash, StateClassEqual> classIndex;
			// The keys the scene's published uses name, with the slot that named each first (UsedPipelineKeys). Only these stay
			// admitted. Any other build warms the caches and is dropped.
			ankerl::unordered_dense::map<PipelineKey, std::uint32_t, PipelineKeyHash> used;
			// Keys built once this session, so a later build of one is a re-creation from warm caches, not a precompile miss.
			ankerl::unordered_dense::set<PipelineKey, PipelineKeyHash> warmed;
			// Keys asked to be built ahead of their first use (WarmLighting), until their build comes in.
			ankerl::unordered_dense::set<PipelineKey, PipelineKeyHash> warming;
			struct Residency
			{
				std::atomic<std::uint32_t> resident{ 0 }, released{ 0 }, dropped{ 0 }, recreated{ 0 };
				// From the scene's first use of a key to the catalog naming it, for keys the scene asked for during play:
				// how many, their total and longest wait, and how many took longer than one, two and four 60 Hz frames.
				std::atomic<std::uint32_t> waits{ 0 }, waitsOver1{ 0 }, waitsOver2{ 0 }, waitsOver4{ 0 };
				std::atomic<std::uint64_t> waitMicros{ 0 }, longestWaitMicros{ 0 };
			};
			// How often each key was released this session, to show keys that leave and come back again and again.
			struct Releases
			{
				std::uint32_t count = 0;
				std::chrono::steady_clock::time_point last;
			};
			ankerl::unordered_dense::map<PipelineKey, Releases, PipelineKeyHash> releases;
			std::atomic<std::uint32_t> keysReleasedThrice{ 0 }, mostReleases{ 0 };
			// When the scene first named each key not yet resident, until the catalog names it.
			ankerl::unordered_dense::map<PipelineKey, std::chrono::steady_clock::time_point, PipelineKeyHash> usedSince;
			Residency residency;
			std::atomic<std::uint32_t> stateClasses{ 0 }, largestClass{ 0 };
			DCLF::Diagnostics::ParityCounter classParity;
			std::atomic<std::uint64_t> classParityChecks{ 0 }, classParityMismatches{ 0 };
			std::uint64_t revision = 0;
			bool dirty = false;  // publish the catalog at the end of the pass
			struct ProgramFamilyCounters
			{
				std::atomic<std::uint32_t> requested{ 0 }, ready{ 0 }, failed{ 0 };
			};
			std::array<ProgramFamilyCounters, Extensions::kProgramFamilies> programFamilyCounters;
			/** @brief The shadow views' set, kept like the main set but built for the shadow map format. */
			struct Shadow : PipelineFamily<ShadowPipelineKey, ShadowPipelineKeyHash, Entry, ankerl::unordered_dense::map<ShadowPipelineKey, ShadowRequest, ShadowPipelineKeyHash>>
			{
				Versions<ShadowSetVersion> versions;
				std::vector<org::services::PipelinePayload> setPipelines;
				std::vector<std::shared_ptr<org::services::LivePipelineSlot>> setSlots;
				std::vector<std::uint64_t> layouts;
				std::vector<std::uint8_t> discards;
			};
			Shadow shadow;
			/** @brief A draw family's two pipelines, rebuilt with each new main set. */
			struct FamilyLane
			{
				bool asked = false;  // built from here on, for every generation
				bool requested = false;
				bool failed = false;
				bool programFailed = false;  // for good
				org::services::PipelinePayload built;
				std::shared_ptr<org::services::LivePipelineSlot> slot;
				// Kept for the process, because a recording may still draw with them.
				std::vector<org::services::PipelinePayload> retired;
				struct Counters
				{
					std::atomic<std::uint32_t> requested{ 0 }, ready{ 0 }, failed{ 0 };
				};
				Counters counters;
			};
			std::array<FamilyLane, kDrawFamilyLanes> families;
			/** @brief The refraction pipeline, rebuilt with each new main set, normals format or write mask. */
			struct Refraction
			{
				bool asked = false;
				bool requested = false;
				bool failed = false;
				bool programFailed = false;  // for good
				std::uint32_t generation = 0;  // Reset starts a new one, so a build for earlier inputs is dropped
				DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
				org::services::PipelinePayload built;
				std::shared_ptr<org::services::LivePipelineSlot> slot;
				// Kept for the process, because a recording may still draw with them.
				std::vector<org::services::PipelinePayload> retired;
				struct Counters
				{
					std::atomic<std::uint32_t> requested{ 0 }, ready{ 0 }, failed{ 0 };
				};
				Counters counters;
				/** @brief Retires the build, keeping it for the process, and keeps the program's verdict. */
				void Reset();
			};
			Refraction refraction;
			/** @brief The forward pipelines. Recordings bind each by handle with no set, so every build is kept for the process. */
			struct Forward : PipelineFamily<ForwardPipelineKey, ForwardPipelineKeyHash, ForwardEntry, ankerl::unordered_dense::set<ForwardPipelineKey, ForwardPipelineKeyHash>>
			{
				std::vector<org::services::PipelinePayload> retired;  // kept for the process
			};
			Forward forward;
		};
		Lane lane;

		/** @brief A manifest line, kept for an expanded key until play asks for it. */
		struct ManifestLine
		{
			std::string tag;
			PipelineWords identity, inputs;
		};
		/** @brief The startup pipeline step's keys, decoded on the main thread from the key sources. Posted once to the lane. */
		struct PrecompileJob
		{
			std::vector<PipelineKey> main;
			// Deferred range keys (water). They build once a world frame posts their range states and targets.
			std::vector<PipelineKey> deferred;
			// The engine states the main keys' and draw families' manifest lines recorded, by state bits.
			ankerl::unordered_dense::map<std::uint32_t, EngineState> states;
			// Shadow keys, with view state ids registered from the lines' rasterizer states.
			std::vector<ShadowPipelineKey> shadow;
			std::vector<ForwardPipelineKey> forward;
			std::array<bool, kDrawFamilyLanes> families{};
			bool refraction = false;
			// The expander's keys among them, with their lines (PipelineExpander.h).
			ankerl::unordered_dense::map<PipelineKey, ManifestLine, PipelineKeyHash> expandedMain;
			ankerl::unordered_dense::map<ShadowPipelineKey, ManifestLine, ShadowPipelineKeyHash> expandedShadow;
			std::string sources;  // each source's line count, for the summary
			std::uint32_t otherTargets = 0;  // lines for another session's targets, skipped
			std::chrono::steady_clock::time_point started;
			// Whether the inputs posted just before the job can build each kind. When they can, the lane holds the job until it has them.
			bool mainInputs = false, shadowInputs = false;
		};
		::RenderGraph::Frame::LatestSlot<PrecompileJob, ::RenderGraph::Frame::WholeValue> precompileSlot;
		std::unique_ptr<PrecompileJob> heldPrecompileJob;  // lane: taken, waiting for its inputs
		/** @brief The startup pipeline step (PipelinePrecompile.cpp). */
		struct Precompile
		{
			// Any thread: the startup gate and the overlay read these.
			std::atomic<bool> pending{ false };
			std::atomic<std::uint32_t> total{ 0 }, built{ 0 }, failed{ 0 }, deferred{ 0 };
			// Main thread.
			bool started = false;
			// The lane's from here on.
			bool active = false;
			// Keys the step requested whose build has not finished. Their builds are not logged as on demand.
			ankerl::unordered_dense::set<PipelineKey, PipelineKeyHash> main;
			ankerl::unordered_dense::set<ShadowPipelineKey, ShadowPipelineKeyHash> shadow;
			ankerl::unordered_dense::set<ForwardPipelineKey, ForwardPipelineKeyHash> forward;
			std::array<bool, kDrawFamilyLanes> families{};
			bool refraction = false;
			// Shadow and forward keys, draw families and the refraction pipeline only the step asked for. Play's request of one takes it out.
			// Main keys need no set: play's are in Lane::used or Lane::warming.
			ankerl::unordered_dense::set<ShadowPipelineKey, ShadowPipelineKeyHash> startupOnlyShadow;
			ankerl::unordered_dense::set<ForwardPipelineKey, ForwardPipelineKeyHash> startupOnlyForward;
			std::array<bool, kDrawFamilyLanes> familyStartupOnly{};
			bool refractionStartupOnly = false;
			// Expanded keys play has not asked for, with their manifest lines. A build of one is not recorded in the manifest until
			// play asks for it, and a failed one is listed as unbuildable. Kept for the session.
			ankerl::unordered_dense::map<PipelineKey, ManifestLine, PipelineKeyHash> expandedMain;
			ankerl::unordered_dense::map<ShadowPipelineKey, ManifestLine, ShadowPipelineKeyHash> expandedShadow;
			// Expanded keys play asked for while they were building. Their lines join the manifest once the build succeeded.
			ankerl::unordered_dense::map<PipelineKey, ManifestLine, PipelineKeyHash> listWhenBuiltMain;
			ankerl::unordered_dense::map<ShadowPipelineKey, ManifestLine, ShadowPipelineKeyHash> listWhenBuiltShadow;
			std::uint32_t expandedFailed = 0;
			// The step's builds queue behind play's. A key play asks for is promoted: its handle while queued, else marked so its build
			// queues with play's when requested. Cleared at the step's end.
			ankerl::unordered_dense::map<PipelineKey, std::shared_ptr<BackgroundBuild>, PipelineKeyHash> backgroundMain;
			ankerl::unordered_dense::map<ShadowPipelineKey, std::shared_ptr<BackgroundBuild>, ShadowPipelineKeyHash> backgroundShadow;
			ankerl::unordered_dense::set<PipelineKey, PipelineKeyHash> playAskedMain;
			ankerl::unordered_dense::set<ShadowPipelineKey, ShadowPipelineKeyHash> playAskedShadow;
			std::uint32_t promoted = 0;
			// A draw family's state bits when its build took a recorded state not yet checked, else ~0.
			std::array<std::uint32_t, kDrawFamilyLanes> familyRecordedBits = MakeFamilyRecordedBits();
			// Draw families built from a recorded state the live one contradicted, built again once their build finished.
			std::array<bool, kDrawFamilyLanes> familyRebuild{};
			// Deferred range keys the manifest listed. Their builds wait for a world frame's range states, so they are not logged
			// as on demand. Kept for the session.
			ankerl::unordered_dense::set<PipelineKey, PipelineKeyHash> listedDeferred;
			// Manifest states used until the render thread reads the live ones, then checked against them.
			ankerl::unordered_dense::map<std::uint32_t, EngineState> recordedStates;
			// Keys built from a recorded state not checked yet, with its bits.
			ankerl::unordered_dense::map<PipelineKey, std::uint32_t, PipelineKeyHash> recordedUse;
			// Keys built from a recorded state the live one contradicted, built again once their first build finished.
			std::vector<PipelineKey> rebuild;
			// CS_DCLF_COLD_REFRACTION_MS: refraction Lighting keys left for play, and the delay before their builds.
			std::uint32_t coldRefractionMs = 0;
			// The stages finished before PrepareStages or the step asked for its own (ShaderPrograms::CountStages), and whether either did.
			std::atomic<std::uint32_t> stageBase{ 0 };
			std::atomic<bool> stagesAsked{ false };
			std::atomic<bool> ended{ false };
			std::uint32_t stageCompiles = 0;
			std::uint32_t otherTargets = 0;
			std::string sources;
			std::chrono::steady_clock::time_point startedAt;
			std::uint64_t pumpBusyAtStart = 0;  // BuildPumpBusyNanoseconds() at the start, for builds at once on average

			static std::array<std::uint32_t, kDrawFamilyLanes> MakeFamilyRecordedBits()
			{
				std::array<std::uint32_t, kDrawFamilyLanes> bits;
				bits.fill(~0u);
				return bits;
			}
		};
		Precompile precompile;
		// Set once DrawPipelines::targets holds the session's formats, for PrepareStages, which reads them on another thread.
		std::atomic<bool> targetsKnown{ false };

		/** @brief The state bits a main line's build reads, for the expander. None for another kind of line. */
		static std::optional<std::uint32_t> ManifestStateBits(const PipelineWords& a_identity);
		/** @brief The manifest tag of a main key: "lighting", or its program family's key name. */
		static std::string MainManifestTag(const PipelineKey& a_key);
		/** @brief A main key's manifest identity: the key's words, the main targets' formats and the winding. */
		static PipelineWords MainManifestIdentity(const PipelineKey& a_key, const TargetFormats& a_targets, bool a_frontCCW);
		/** @brief A deferred range key's manifest tag ("deferred-<key name>") and identity (the key's words and the winding). */
		static std::string DeferredManifestTag(const PipelineKey& a_key);
		static PipelineWords DeferredManifestIdentity(const PipelineKey& a_key, bool a_frontCCW);
		/** @brief Decodes a deferred line. False when malformed or not a deferred range family's key. */
		static bool DeferredFromManifest(std::string_view a_tag, const PipelineWords& a_identity, PipelineKey& a_key, bool& a_frontCCW);
		/** @brief A main key's manifest inputs: its state bits and the engine state read for them. */
		static PipelineWords EngineStateWords(std::uint32_t a_bits, const EngineState& a_state);
		/** @brief Decodes a main line. False when malformed. */
		static bool MainFromManifest(const PipelineWords& a_identity, const PipelineWords& a_inputs, PipelineKey& a_key, TargetFormats& a_targets, bool& a_frontCCW,
			std::uint32_t& a_bits, EngineState& a_state);
		/** @brief A shadow key's manifest identity: the key's words without the session's view state id, the format and the view's rasterizer state. */
		static PipelineWords ShadowManifestIdentity(const ShadowPipelineKey& a_key, DXGI_FORMAT a_format, const ShadowRasterState& a_state);
		/** @brief Decodes a shadow line. The key's view state is left 0. False when malformed. */
		static bool ShadowFromManifest(const PipelineWords& a_identity, ShadowPipelineKey& a_key, DXGI_FORMAT& a_format, ShadowRasterState& a_state);
		/** @brief Decodes state words (EngineStateWords). False when malformed or not for a_bits. */
		static bool EngineStateFromWords(const PipelineWords& a_inputs, std::uint32_t a_bits, EngineState& a_state);
		/** @brief A forward key's manifest identity: the key's words, its view's targets and the winding. */
		static PipelineWords ForwardManifestIdentity(const ForwardPipelineKey& a_key, const ForwardTargets& a_targets, bool a_frontCCW);
		/** @brief Decodes a forward line. False when malformed. */
		static bool ForwardFromManifest(const PipelineWords& a_identity, ForwardPipelineKey& a_key, ForwardTargets& a_targets, bool& a_frontCCW);
		/** @brief A draw family's manifest tag: kDrawFamilyPipelineTagPrefix and its key name. */
		static std::string DrawFamilyManifestTag(Api::DrawFamily a_family);
		/** @brief A draw family's manifest identity: the main targets and the winding. Its inputs are its write mode's state words. */
		static PipelineWords DrawFamilyManifestIdentity(const TargetFormats& a_targets, bool a_frontCCW);
		/** @brief Decodes a draw family's identity. False when malformed. */
		static bool DrawFamilyFromManifest(const PipelineWords& a_identity, TargetFormats& a_targets, bool& a_frontCCW);
		/** @brief The refraction pipeline's manifest identity: the normals format, the depth format, the write mask and the winding. */
		static PipelineWords RefractionManifestIdentity(DXGI_FORMAT a_format, DXGI_FORMAT a_depthFormat, std::uint8_t a_writeMask, bool a_frontCCW);
		/** @brief Lane. Whether only the startup step asked for the key: nothing in the scene needs it yet. */
		bool StartupOnly(const PipelineKey& a_key) const;
		bool StartupOnly(const ShadowPipelineKey& a_key) const;
		bool StartupOnly(const ForwardPipelineKey& a_key) const;
		/**
		 * @brief Lane. A key only the startup step asked for cannot be built. It leaves the lane and the manifest, or joins the unbuildable
		 * list when the expander made it. If the scene asks for it later, it is requested as a new key.
		 */
		void ForgetStartupKey(const PipelineKey& a_key, std::string_view a_why);
		void ForgetStartupKey(const ShadowPipelineKey& a_key, std::string_view a_why);
		void ForgetStartupKey(const ForwardPipelineKey& a_key, std::string_view a_why);
		void ForgetStartupFamily(std::size_t a_family, std::string_view a_why);
		void ForgetStartupRefraction(std::string_view a_why);
		static std::string_view ProgramFailureReason(const ProgramFailure& a_failure);
		/** @brief Ends the session when a stage of a program the scene needs did not compile, since nothing else draws what needs it. */
		static void RequireCompiled(const ProgramFailure& a_failure);
		/** @brief Lane. A key's build succeeded: records its line if play asked for the expanded key while it was building. */
		template <class Key, class Hash>
		static void ListBuilt(ankerl::unordered_dense::map<Key, ManifestLine, Hash>& a_lines, const Key& a_key)
		{
			const auto found = a_lines.find(a_key);
			if (found == a_lines.end())
				return;
			PipelineManifest::Get().Record(found->second.tag, found->second.identity, found->second.inputs);
			a_lines.erase(found);
		}
		/**
		 * @brief Lane. Play asked for a main key. If the expander made it, it joins the local manifest: now if it is built, else once its
		 * build succeeded.
		 */
		void PromoteExpanded(const PipelineKey& a_key);
		/** @brief The lane. Play asked for a key the startup step asked for first: its build moves ahead of the step's other builds. */
		void PromoteBackground(const PipelineKey& a_key);
		void PromoteBackgroundShadow(const ShadowPipelineKey& a_key);
		/** @brief Lane. PromoteExpanded for a shadow key. */
		void PromoteExpandedShadow(const ShadowPipelineKey& a_key);
		/**
		 * @brief Render thread (or the main thread before any world frame). A shadow rasterizer state's id, registering it when new.
		 * a_added is set when it was new, and the caller logs and posts the inputs.
		 */
		std::uint32_t ShadowRasterStateIdOf(const ShadowRasterState& a_state, bool& a_added);
		/** @brief Lane. Requests the posted job's keys, once its inputs are in. */
		void TakePrecompileJob();
		/** @brief Lane, the end of a pass. Counts the step's finished keys, and ends the step when none is left. */
		void UpdatePrecompile();
		/** @brief Lane, when the inputs changed. Checks recorded states against the live ones the render thread read. */
		void ValidateRecordedStates();
		/** @brief Lane. Builds again the keys whose recorded state was contradicted, once their first build has finished. */
		void RebuildContradicted();

		/** @brief Publishes a family's admitted pipelines and hands out the published indices. */
		template <class Family, class Version, class Publish, class OnReady>
		typename Versions<Version>::PublishResult PublishAdmitted(Family& a_family, Versions<Version>& a_versions, std::uint32_t a_admitted, const char* a_what, Publish&& a_publish, OnReady&& a_onReady)
		{
			using Result = typename Versions<Version>::PublishResult;
			const auto result = a_versions.Publish(a_admitted, a_publish);
			if (result == Result::Published)
				a_family.counters.setPublishes.fetch_add(1, std::memory_order_relaxed);
			if (result == Result::Waiting)
				a_family.counters.setWaits.fetch_add(1, std::memory_order_relaxed);
			if ((result == Result::Current || result == Result::Published) && a_versions.handedOut != a_admitted) {
				a_versions.handedOut = a_admitted;
				for (auto& [key, entry] : a_family.entries)
					if (entry.index == kNotReady && entry.slot != kNotReady) {
						entry.index = entry.slot;
						a_family.counters.ready.fetch_add(1, std::memory_order_relaxed);
						a_onReady(key);
					}
				lane.dirty = true;
			} else if (result == Result::Failed && !a_versions.failureLogged) {
				a_versions.failureLogged = true;
				logger::warn("[DCLF] Could not publish the {} ({} pipelines admitted)", a_what, a_admitted);
			}
			return result;
		}

		static void DrainLaneThunk();
		void DrainLane();
		/** @brief Requests a key's program, then its pipeline, or parks it until what it lacks arrives. */
		void TryRequest(const PipelineKey& a_key);
		/**
		 * @brief TryRequest for a DeferredRanges family's key: each range's program and engine state, then one build of every range's
		 * pipeline. A key that a range cannot draw in fails, so its objects stay native.
		 */
		void TryRequestDeferred(const PipelineKey& a_key, std::uint32_t a_slot);
		/** @brief Warns about an on-demand build, with its nearest requested relative. */
		void LogOnDemandBuild(const PipelineKey& a_key, Api::ProgramFamily a_family, std::uint32_t a_slot) const;
		/** @brief Starts the forward pipelines over, keeping the built ones for the process. */
		void ResetForward();
		/** @brief After a shader reload moved the sources, request every parked or failed key again. */
		void RetryAfterSourcesMoved();
		/**
		 * @brief Once a reload swapped pipeline slots, take the new payloads wherever the lane keeps them. Changed sets get new versions
		 * and the catalog is published again. This is the one reload step for every kind.
		 */
		void AdoptLivePipelines();
		/** @brief a_index's Z-prepass group and state class. */
		void IndexMainBuilt(std::uint32_t a_index, const Built& a_built);
		/** @brief Rebuilds the main set's groups and classes from its pipelines, in index order, with no free positions. */
		void ReindexMainSet();
		/** @brief Admits completed builds, publishes a set version and hands out their indices. */
		void AdmitLane();
		/**
		 * @brief Takes the scene's newest used keys: requests the keys it names that the lane lacks, and releases the admitted ones it no
		 * longer names.
		 */
		void TakeUsedKeys();
		/** @brief Requests the keys WarmLighting named. */
		void TakeWarmRequests();
		/** @brief Takes the draw families' shaders set since the last pass. True when one changed. */
		bool TakeDrawFamilySources();
		/** @brief Pipeline lane. Starts the builds RequestCode asked for. */
		void TakeCodeRequests();
		/**
		 * @brief The key's last scene user left. It leaves the lane: an admitted pipeline gives up its set index, class position and Z
		 * group membership, and the next set version and catalog leave it out. Older versions keep it until their holders retire.
		 */
		void ReleaseMain(const PipelineKey& a_key);
		/** @brief Takes an admitted pipeline out of the main set and frees its index for the next. */
		void ReleaseIndex(std::uint32_t a_index);
		/** @brief Whether only the scene's keys stay built. Off with CS_DCLF_PIPELINE_RESIDENCY=0: every build stays for the session. */
		static bool SceneResidency();
		/** @brief The main set's pipelines resident in the lane now. */
		std::uint32_t ResidentMain() const;
		void TryRequestShadow(const ShadowPipelineKey& a_key);
		void AdmitShadow();
		void TryRequestFamily(Api::DrawFamily a_family);
		void TryRequestFamilies();
		void TakeFamilyRequests();
		/** @brief Retries draw family keys that waited on the finished programs. */
		void RetryFamilyPrograms(const ShaderPrograms::Finished& a_finished);
		void TryRequestForward(const ForwardPipelineKey& a_key);
		void TryRequestRefraction();
		/** @brief The forward targets changed, so every forward key is built again. */
		void RecreateForward(const ForwardTargets& a_from, const ForwardTargets& a_to);
		void AdmitFamiliesAndForward();
		void PublishCatalog();
		std::string NearestShadowKey(const ShadowPipelineKey& a_key) const;
		/** @brief For warnings. The requested key with the fewest differing bits, and what differs. */
		std::string NearestKey(const PipelineKey& a_key) const;
		static std::string DescribeKey(const PipelineKey& a_key)
		{
			const auto family = KeyFamily(a_key.rasterFlags);
			return fmt::format("VS {:08X} PS {:08X} pass {:08X} ({}), raster {:X}, vertex layout {:016X}, runtime VS {:08X} PS {:08X}", a_key.vertexDescriptor,
				a_key.pixelDescriptor, a_key.passDescriptor,
				family != Api::ProgramFamily::Count ? std::string_view(Extensions::ProgramFamilyOf(family).keyName) : LightingTechniqueName((a_key.passDescriptor >> 24) & 0x3f),
				a_key.rasterFlags, a_key.vertexLayout, a_key.runtimeVertex, a_key.runtimePixel);
		}

		bool Initialize();

		/** @brief Initialize's command signatures. False when a required one could not be made. */
		bool CreateDrawSignatures();

		/** @brief A triangle-list pipeline description with no vertex input. Create throws on failure. */
		// The build thread's code request, while it repeats a build for one: Create adds each colour pipeline's code.
		static inline thread_local std::vector<PipelineCodeRequest::Code>* t_codes = nullptr;
		struct PipelineDesc
		{
			PipelineDesc(rhi::PipelineLayoutHandle a_layout, std::span<const std::byte> a_vertex, std::span<const std::byte> a_pixel, DXGI_FORMAT a_depthFormat) :
				layout{ a_layout }, vertex{ rhi::ShaderStage::Vertex, { a_vertex.data(), static_cast<std::uint32_t>(a_vertex.size()) }, "main" },
				pixel{ rhi::ShaderStage::Pixel, { a_pixel.data(), static_cast<std::uint32_t>(a_pixel.size()) }, "main" }, hasPixel(!a_pixel.empty()),
				depthFormat{ rhi::helpers::ToRHI(a_depthFormat) }
			{
				blend.bs.numAttachments = 0;
				// AMD's Vulkan driver runs pixel shaders in waves of 64. The large lighting shaders need nearly every register and branch a
				// lot, and run faster in waves of 32: fewer lanes wait on a branch only some take, and small triangles leave fewer empty.
				// Small shaders (depth, shadows, effects) run faster in waves of 64.
				if (a_pixel.size() >= kWave32PixelBytes)
					pixel.preferredWaveSize = 32;
			}
			/** @brief The SPIR-V size from which a pixel shader asks for waves of 32. */
			static constexpr std::size_t kWave32PixelBytes = 128 * 1024;
			rhi::SubobjLayout layout;
			rhi::SubobjShader vertex, pixel;
			bool hasPixel;
			rhi::SubobjRaster raster{};
			rhi::SubobjDepth depth{};
			rhi::SubobjBlend blend{};
			rhi::SubobjRTVs targets{};
			rhi::SubobjDSV depthFormat;
			rhi::SubobjInputLayout input{};  // always empty, the vertex stages pull their attributes
			rhi::SubobjFlags flags{};

			/** @brief Adds a colour target, blended per its index's blend attachment. */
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
			/** @brief The state class part: everything Create passes but the modules, plus the pixel module's fragment interface. */
			PipelineStateDesc State(const SpirvReflection& a_pixel) const
			{
				PipelineStateDesc state;
				state.raster = raster.rs;
				state.depth = depth.ds;
				state.blend = blend.bs;
				state.targets = targets.rt;
				state.depthFormat = depthFormat.dsv;
				state.topology = rhi::PrimitiveTopology::TriangleList;
				state.flags = flags.flags;
				state.hasPixel = hasPixel;
				if (hasPixel) {
					const std::span<const std::byte> module(static_cast<const std::byte*>(pixel.bytecode.data), pixel.bytecode.size);
					state.outputLocations = a_pixel.outputLocations;
					FragmentExports(module, state.exportsDepth, state.exportsSampleMask);
					state.defersDepth = FragmentDefersDepth(module);
				}
				return state;
			}
			void Create(rhi::Device a_device, rhi::PipelinePtr& a_out, std::string_view a_what) const
			{
				const rhi::SubobjPrimitiveTopology topology{ rhi::PrimitiveTopology::TriangleList };
				const rhi::PipelineStreamItem items[] = {
					rhi::Make(layout), rhi::Make(vertex), rhi::Make(raster), rhi::Make(depth), rhi::Make(blend), rhi::Make(targets), rhi::Make(depthFormat),
					rhi::Make(topology), rhi::Make(input), rhi::Make(flags), rhi::Make(pixel),
				};
				// DXVK_PIPELINE_STATS logs statistics under this name.
				const std::string label = fmt::format("DCLF {}", a_what);
				rhi::vulkan::set_pipeline_statistics_label(label.c_str());
				PipelineCodeRequest::Code code{ label, {} };
				const bool wantsCode = t_codes && a_what.ends_with("color");
				if (wantsCode)
					rhi::vulkan::set_pipeline_cache_data_sink(&code.data);
				const auto result = a_device.CreatePipeline(items, static_cast<std::uint32_t>(std::size(items)) - (hasPixel ? 0u : 1u), a_out);
				if (wantsCode) {
					rhi::vulkan::set_pipeline_cache_data_sink(nullptr);
					if (!code.data.empty())
						t_codes->push_back(std::move(code));
				}
				rhi::vulkan::set_pipeline_statistics_label(nullptr);
				// The capture's pipelines.csv, and the check of the fragment stage against the depth state.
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
				// DXVK_SHADER_DUMP_PATH: dump the pixel stage's SPIR-V beside DXVK's dumps.
				if (static const char* dump = std::getenv("DXVK_SHADER_DUMP_PATH"); dump && *dump && hasPixel && pixel.bytecode.data) {
					std::string file = label;
					for (auto& c : file)
						if (!std::isalnum(static_cast<unsigned char>(c)))
							c = '_';
					std::ofstream(std::filesystem::path(dump) / (file + ".fs.spv"), std::ios::binary)
						.write(static_cast<const char*>(pixel.bytecode.data), static_cast<std::streamsize>(pixel.bytecode.size));
				}
				if (result != rhi::Result::Ok)
					throw std::runtime_error(fmt::format("CreatePipeline ({}) failed ({})", a_what, static_cast<int>(result)));
			}
		};

		/** @brief A SPIR-V module's hash. */
		static std::uint64_t ModuleHash(std::span<const std::byte> a_module) { return ankerl::unordered_dense::detail::wyhash::hash(a_module.data(), a_module.size()); }

		/** @brief Parses SPIR-V modules, or throws. */
		template <std::size_t N>
		static std::array<SpirvReflection, N> Parse(const std::array<std::span<const std::byte>, N>& a_modules)
		{
			std::array<SpirvReflection, N> out;
			for (std::size_t i = 0; i < N; ++i)
				if (!out[i].Parse(a_modules[i]))
					throw std::runtime_error("not SPIR-V");
			return out;
		}

		/** @brief A draw family's depth pipeline and one colour pipeline per colour program. */
		static org::services::PipelinePayload BuildDrawFamily(rhi::Device a_device, rhi::PipelineLayoutHandle a_zLayout, const ShaderPrograms::DrawProgram* a_program,
			std::uint8_t a_colours, bool a_visibility, TargetFormats a_targets, rhi::BlendState a_blend, bool a_frontCCW, std::string_view a_label);

		/**
		 * @brief The refraction pipeline. FUN_1414b4860 binds kREFRACTION_NORMALS alone as RT0 with depth LESS_EQUAL and no writes.
		 * No culling, because the pixel stage discards one-sided back faces itself.
		 */
		static org::services::PipelinePayload BuildRefraction(rhi::Device a_device, rhi::PipelineLayoutHandle a_layout, const ShaderPrograms::ShadowProgram* a_program,
			DXGI_FORMAT a_format, DXGI_FORMAT a_depthFormat, std::uint8_t a_writeMask, bool a_frontCCW);

		/** @brief A forward pipeline. A second target for first-person motion vectors is written unblended, since those members are opaque. */
		static org::services::PipelinePayload BuildForward(rhi::Device a_device, rhi::PipelineLayoutHandle a_zLayout, const ShaderPrograms::ForwardProgram* a_program,
			ForwardTargets a_targets, rhi::CullMode a_cull, bool a_frontCCW);

		/**
		 * @brief A forward or decal key's pipelines. An attachment the pixel stage does not output keeps its contents, as DXVK builds the
		 * engine's pipeline. Its Z key is never shared.
		 */
		static org::services::PipelinePayload BuildForwardOrDecal(const ProgramFamilySlot& a_slot, std::string_view a_keyName, rhi::Device a_device,
			rhi::PipelineLayoutHandle a_layout, rhi::PipelineLayoutHandle a_zLayout, PipelineKey a_key, const ShaderPrograms::Program* a_program, TargetFormats a_targets,
			EngineState a_state, bool a_frontCCW);
		/** @brief A forward key's plain colour pipeline. If the pulled stages will not build it stays null and the key's other pipelines stand. */
		static void BuildPulledColour(rhi::Device a_device, rhi::PipelineLayoutHandle a_zLayout, std::span<const std::byte> a_vertex, std::span<const std::byte> a_pixel,
			const PipelineDesc& a_colour, std::string_view a_name, Built& a_built, rhi::PipelinePtr Built::* a_into = &Built::pulledColour);

		static org::services::PipelinePayload Build(rhi::Device a_device, rhi::PipelineLayoutHandle a_layout, rhi::PipelineLayoutHandle a_zLayout, PipelineKey a_key,
			const ShaderPrograms::Program* a_program, TargetFormats a_targets, EngineState a_state, bool a_frontCCW);

		/** @brief What one deferred range's pipeline of a key is built from. A null program draws the key's own. */
		struct DeferredRangeBuild
		{
			bool drawn = false;
			std::shared_ptr<const ShaderPrograms::Program> program;
			std::shared_ptr<const ShaderPrograms::Program> alternate;  // null when every frame draws the program above
			DeferredEngineState state;
			DeferredTargets targets;
			bool twoSided = true;
		};
		/**
		 * @brief A DeferredRanges key's pipelines: a plain pipeline per range it draws in, and one for the range's alternate program, in the
		 * Z-prepass layout, from the pulled stages, with the engine's blend, depth and stencil state. Throws when a range's pipeline cannot
		 * be built, so the key stays native.
		 */
		static org::services::PipelinePayload BuildDeferred(const ProgramFamilySlot& a_slot, std::string_view a_keyName, rhi::Device a_device,
			rhi::PipelineLayoutHandle a_zLayout, PipelineKey a_key, const ShaderPrograms::Program& a_program,
			const std::array<DeferredRangeBuild, Api::kDeferredRanges>& a_ranges, DXGI_FORMAT a_depthFormat, bool a_frontCCW);

		/** @brief One shadow pipeline, depth only with LESS and writes. A two-sided caster draws without culling, as the engine's Utility pass does. */
		static org::services::PipelinePayload BuildShadow(rhi::Device a_device, rhi::PipelineLayoutHandle a_layout, ShadowPipelineKey a_key,
			const ShaderPrograms::ShadowProgram* a_program, DXGI_FORMAT a_depthFormat, ShadowRasterState a_state);

		bool CreateSignature(SetVersion::ClassSets& a_class, std::uint32_t a_variant);
		/** @brief a_index's place in its state class: a free position if the class has one, else a new one. Makes the class when it is the first. */
		void AdmitToClass(const Built& a_built, std::uint32_t a_index);
		/**
		 * @brief Brings every class's sets of a_version to the lane's members. A free position holds a live member of its class, and a class
		 * with none left has no sets.
		 */
		bool ApplyClasses(SetVersion& a_version);
		/**
		 * @brief CS_DCLF_PARITY. Checks every class of a just-published version against its members.
		 * A member whose state differs from its class's first pipeline would draw with the wrong fixed-function state.
		 */
		void CheckClasses(const SetVersion& a_version);
		/** @brief CheckClasses for one class. */
		template <class Check>
		static void CheckClassMembers(const SetVersion& a_version, std::uint32_t a_class, const std::vector<std::uint32_t>& a_members,
			std::vector<std::uint8_t>& a_seen, Check&& a_check);

		/**
		 * @brief Brings a_set's positions [0, a_count) to a_pipeline's handles, writing only the runs that differ from a_written, and creating
		 * the set and its signatures if absent. Nothing references the set's version, so any position may be written.
		 */
		template <class GetPipeline, class CreateSignatures>
		bool ApplyToSet(rhi::IndirectPipelineSetPtr& a_set, std::vector<rhi::PipelineHandle>& a_written, std::uint32_t a_count, std::uint32_t a_capacity, const char* a_name,
			GetPipeline&& a_pipeline, CreateSignatures&& a_createSignatures)
		{
			if (!a_set) {
				a_written.clear();
				if (device.CreateIndirectPipelineSet(rhi::IndirectPipelineSetDesc{ a_pipeline(0), a_capacity }, a_set) != rhi::Result::Ok)
					return false;
				a_set->SetName(a_name);
				if (!a_createSignatures())
					return false;
				a_written.push_back(a_pipeline(0));
			}
			if (a_written.size() > a_count)
				a_written.resize(a_count);
			const auto same = [](const rhi::PipelineHandle& a_left, const rhi::PipelineHandle& a_right) {
				return a_left.index == a_right.index && a_left.generation == a_right.generation;
			};
			std::vector<rhi::PipelineHandle> run;
			for (std::uint32_t position = 0; position < a_count;) {
				if (position < a_written.size() && same(a_written[position], a_pipeline(position))) {
					++position;
					continue;
				}
				const std::uint32_t from = position;
				run.clear();
				for (; position < a_count && !(position < a_written.size() && same(a_written[position], a_pipeline(position))); ++position)
					run.push_back(a_pipeline(position));
				if (device.UpdateIndirectPipelineSet(a_set->GetHandle(), from, { run.data(), static_cast<std::uint32_t>(run.size()) }) != rhi::Result::Ok)
					return false;
				if (a_written.size() < position)
					a_written.resize(position);
				std::copy(run.begin(), run.end(), a_written.begin() + from);
			}
			return true;
		}
	};
}
