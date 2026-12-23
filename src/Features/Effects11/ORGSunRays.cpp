#include "ORGSunRays.h"
#include "Snapshot/EngineReads.h"

#include "RenderGraph/Fatal.h"
#include "Utils/Switches.h"
#include <winrt/base.h>

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/CloudShadows.h"
#include "Features/CloudShadows/ORGCloudShadows.h"
#include "Features/TerrainBlending/ORGTerrainBlending.h"
#include "Features/TerrainShadows.h"
#include "Features/TerrainShadows/ORGTerrainShadows.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"
#include "Utils/Logging.h"
#include "VanillaBinding.h"
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
#	include "RenderGraph/ProgramBuild.h"
#endif

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/PassBuilders.h>
#include <Render/LatchBlock.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/ExternalTextureResource.h>
#include <rhi_helpers.h>

#include <algorithm>
#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace
{
	constexpr const char* kClientId = "cs.e11-rays";
	constexpr const char* kShaderDir = "Effects11/";
	// Volumetric rays first, then sun rays, as the D3D11 path draws them.
	constexpr std::int32_t kVolumetricOrder = 100;
	constexpr std::int32_t kSunRaysOrder = 200;

	// The commit opens the entries of the effects the frame gave the graph.
	constexpr std::uint32_t kVolumetricDraws = 0;  // the raymarch and the apply pass
	constexpr std::uint32_t kBlurH = 1;
	constexpr std::uint32_t kBlurV = 2;
	constexpr std::uint32_t kSunDraws = 3;  // the mask, the blurs and the composite
	constexpr std::uint32_t kGateEntries = 4;

	using ShaderBindings::Handle;
	using RenderGraph::AnchorPasses::Bind;
	namespace RF = RenderGraph::Frame;
	namespace AP = RenderGraph::AnchorPasses;

	// BlurVolumetricRaysCS's TG_DIM - WINDOW * 2.
	constexpr std::uint32_t kBlurGroupPixels = 256 - 12 * 2;

	/** @brief Mirrors VLData in Effects11/VolumetricRaysData.hlsli. */
	struct VLData
	{
		std::int32_t screenX, screenY, screenXMin1, screenYMin1;
	};
	static_assert(sizeof(VLData) == 16);

	// The half-res size, then each sun ray pass's constants.
	struct LatchData
	{
		VLData vl;
		std::array<Effects11::SunRaysData, ORGSunRays::kSunRaysPasses> sun;
	};
	static_assert(offsetof(LatchData, sun) % 16 == 0 && sizeof(Effects11::SunRaysData) % 16 == 0);

	constexpr std::uint32_t kVLOffset = static_cast<std::uint32_t>(offsetof(LatchData, vl));

	constexpr std::uint32_t SunOffset(std::uint32_t a_pass)
	{
		return static_cast<std::uint32_t>(offsetof(LatchData, sun) + a_pass * sizeof(Effects11::SunRaysData));
	}

	// Push blocks in each resource list's order.
	struct RaymarchBlock
	{
		SharedConstants::Handles shared;
		Handle sampler, depth, shadowHeights, cloudShadows;
	};
	static_assert(sizeof(RaymarchBlock) == 32);

	struct BlurBlock
	{
		Handle input, linearDepth, output;
		ShaderBindings::Latch vl;
	};
	static_assert(sizeof(BlurBlock) == 20);

	struct ApplyBlock
	{
		SharedConstants::Handles shared;
		Handle scattering, raymarchDepth;
		ShaderBindings::Latch vl;
		Handle depth;
	};
	static_assert(sizeof(ApplyBlock) == 36);

	struct SunRaysBlock
	{
		SharedConstants::Handles shared;
		Handle sampler, rays;
		ShaderBindings::Latch data;
		Handle depth, cloudShadows;
	};
	static_assert(sizeof(SunRaysBlock) == 40);

	struct Source
	{
		FrameAnchors::Texture resource;
		std::string name;

		explicit operator bool() const { return resource || !name.empty(); }
		bool operator==(const Source&) const = default;
	};

	org::DeclaredViewToken Read(org::PassBuilder& a_builder, const Source& a_source)
	{
		if (a_source.resource)
			return a_builder.ShaderResource(a_source.resource).View();
		return a_builder.ShaderResource(org::ResourceIdentifier(a_source.name)).View();
	}

	/** @brief The seven programs for one kMAIN format. Built on the programs lane. */
	struct RaysPrograms
	{
		std::shared_ptr<const RasterProgram> raymarch, apply, sunMask, sunBlur, sunComposite;
		std::shared_ptr<const ComputeProgram> blurH, blurV;
		rhi::Format mainFormat = rhi::Format::Unknown;
	};

	/** @brief What the programs are built from: kMAIN's format, and the shader cache clears so far. */
	struct ProgramKey
	{
		std::uint32_t format = 0;
		std::uint32_t clears = 0;

		bool operator==(const ProgramKey&) const = default;
	};

	/** @brief Made at setup and kept: the latch, the gate, the sampler and the five declared textures. */
	struct Fixed
	{
		std::shared_ptr<org::LatchBlock> latch;
		std::shared_ptr<RenderGraph::RunGate> gate;
		org::OwnedDescriptorBinding linearSampler;
		// Volumetric scattering, the blur's other half and the raymarch depth, then the sun rays' ping-pong pair.
		RF::DeclaredTexture2D vlScattering, vlBlur, vlDepth, sunA, sunB;
	};

	/**
	* @brief What the client is made for. The areas are part of it, since a kept recording fixes its viewports. The sources
	* are observed by Effects11's Draw* calls, not frame variables.
	*/
	struct Shape
	{
		ORGSunRays::Sizes sizes;
		FrameAnchors::Texture main;
		Source depth, shadowHeights, cloudShadows;
		std::shared_ptr<const RaysPrograms> programs;
		bool volumetric = false;  // the volumetric rays' passes are in the client
		bool sun = false;         // the sun rays' passes are

		bool operator==(const Shape&) const = default;
	};

	/** @brief Immutable once registered. */
	struct RaysState
	{
		Shape shape;
		std::shared_ptr<const Fixed> fixed;
	};

	/** @brief A declared texture as passes declare it: its slot, so a new version needs no build. */
	FrameAnchors::Texture Slot(const RF::DeclaredTexture2D& a_texture)
	{
		return AP::TextureOf(*a_texture);
	}

	/** @brief Its revision never changes, so its recording is kept. */
	struct RaysFrame
	{
		std::shared_ptr<const RaysState> state;
		RasterProgram::Viewport area{};
		std::uint32_t index = 0;
	};

	/**
	* @brief The area a pass draws on the target version it is prepared for. A resize can record a client once more for the new versions
	* before the client made for them switches in, so a client that draws whole textures takes the version's size, not its shape's.
	*/
	RasterProgram::Viewport AreaOn(const RaysState& a_state, const FrameAnchors::Texture& a_target, bool a_half, const org::PassPrepareContext& a_context)
	{
		const auto& sizes = a_state.shape.sizes;
		const auto target = a_target.PreparedSize(a_context);
		RasterProgram::Viewport area{};
		area.width = target.width;
		area.height = target.height;
		if (sizes.halfWidth != sizes.halfTexWidth || sizes.halfHeight != sizes.halfTexHeight) {
			area.width = (std::min)(area.width, a_half ? sizes.halfWidth : sizes.width);
			area.height = (std::min)(area.height, a_half ? sizes.halfHeight : sizes.height);
		}
		return area;
	}

	/** @brief Does no work on runs whose commit did not open the entry. */
	void GatedDraw(const RaysState& a_state, std::uint32_t a_entry, const RasterProgram& a_program, RasterProgram::DrawDesc a_desc,
		org::PassRecordContext& a_recording)
	{
		a_desc.indirect = &a_state.fixed->gate->Latch();
		a_desc.indirectOffset = a_state.fixed->gate->Offset(a_entry);
		a_program.Draw(a_recording, a_desc);
	}

	// ---- Volumetric rays ----

	struct RaymarchBindings
	{
		SharedConstants::Bindings shared;
		org::DeclaredViewToken scattering, depthOut, depth, shadowHeights, cloudShadows;
		bool hasShadowHeights = false, hasCloudShadows = false;
	};

	/** @brief Its own pass, since it has two targets and reads other clients' textures by name, which AnchorPasses::Draw does not cover. */
	class RaymarchPass final : public org::TypedRenderGraphPass<RaymarchPass, RaysFrame, RaymarchBindings>
	{
	public:
		explicit RaymarchPass(std::shared_ptr<const RaysState> a_state) :
			state(std::move(a_state)) {}

		RaymarchBindings Declare(org::PassBuilder& a_builder)
		{
			const auto& s = *state;
			RaymarchBindings b{};
			b.shared = SharedConstants::Declare(a_builder);
			b.scattering = a_builder.RenderTarget(Slot(s.fixed->vlScattering)).View();
			b.depthOut = a_builder.RenderTarget(Slot(s.fixed->vlDepth)).View();
			b.depth = Read(a_builder, s.shape.depth);
			if (s.shape.shadowHeights) {
				b.shadowHeights = Read(a_builder, s.shape.shadowHeights);
				b.hasShadowHeights = true;
			}
			if (s.shape.cloudShadows) {
				b.cloudShadows = Read(a_builder, s.shape.cloudShadows);
				b.hasCloudShadows = true;
			}
			return b;
		}

		void Revision(std::vector<std::uint64_t>& a_out) const { FrameAnchors::RevisionOf(a_out, state.get()); }

		RaysFrame Prepare(const RaymarchBindings&, const org::PassPrepareContext& a_context) const { return { state, AreaOn(*state, Slot(state->fixed->vlScattering), true, a_context) }; }

		static void Record(const RaymarchBindings& a_bindings, const RaysFrame& a_frame, org::PassRecordContext& a_recording)
		{
			const auto& s = *a_frame.state;
			RaymarchBlock block{};
			block.shared = SharedConstants::Index(a_recording, a_bindings.shared);
			block.sampler = s.fixed->linearSampler.Index();
			block.depth = a_recording.Index(a_bindings.depth);
			block.shadowHeights = a_bindings.hasShadowHeights ? a_recording.Index(a_bindings.shadowHeights) : 0;
			block.cloudShadows = a_bindings.hasCloudShadows ? a_recording.Index(a_bindings.cloudShadows) : 0;
			// The raymarch writes every texel of the area, so nothing to keep.
			const std::array<RasterProgram::Colour, 2> colours{ { { .view = &a_bindings.scattering, .load = rhi::LoadOp::DontCare },
				{ .view = &a_bindings.depthOut, .load = rhi::LoadOp::DontCare } } };
			GatedDraw(s, kVolumetricDraws, *s.shape.programs->raymarch,
				{ .colours = colours,
					.viewport = a_frame.area,
					.constants = ShaderBindings::Data(block),
					.debugName = "Effects11::VolumetricRays Raymarch" },
				a_recording);
		}

	private:
		std::shared_ptr<const RaysState> state;
	};

	struct ApplyBindings
	{
		SharedConstants::Bindings shared;
		org::DeclaredViewToken main, scattering, raymarchDepth, depth;
	};

	/** @brief Upsamples and lights the blurred scattering, added to kMAIN. */
	class ApplyPass final : public org::TypedRenderGraphPass<ApplyPass, RaysFrame, ApplyBindings>
	{
	public:
		explicit ApplyPass(std::shared_ptr<const RaysState> a_state) :
			state(std::move(a_state)) {}

		ApplyBindings Declare(org::PassBuilder& a_builder)
		{
			const auto& s = *state;
			ApplyBindings b{};
			b.shared = SharedConstants::Declare(a_builder);
			b.main = a_builder.RenderTarget(s.shape.main).View();
			b.scattering = a_builder.ShaderResource(Slot(s.fixed->vlScattering)).View();
			b.raymarchDepth = a_builder.ShaderResource(Slot(s.fixed->vlDepth)).View();
			b.depth = Read(a_builder, s.shape.depth);
			return b;
		}

		void Revision(std::vector<std::uint64_t>& a_out) const { FrameAnchors::RevisionOf(a_out, state.get()); }

		RaysFrame Prepare(const ApplyBindings&, const org::PassPrepareContext& a_context) const { return { state, AreaOn(*state, state->shape.main, false, a_context) }; }

		static void Record(const ApplyBindings& a_bindings, const RaysFrame& a_frame, org::PassRecordContext& a_recording)
		{
			const auto& s = *a_frame.state;
			ApplyBlock block{};
			block.shared = SharedConstants::Index(a_recording, a_bindings.shared);
			block.scattering = a_recording.Index(a_bindings.scattering);
			block.raymarchDepth = a_recording.Index(a_bindings.raymarchDepth);
			block.vl = ShaderBindings::LatchOf(*s.fixed->latch, a_recording.Run(), kVLOffset);
			block.depth = a_recording.Index(a_bindings.depth);
			const RasterProgram::Colour colour{ .view = &a_bindings.main, .load = rhi::LoadOp::Load };
			GatedDraw(s, kVolumetricDraws, *s.shape.programs->apply,
				{ .colours = { &colour, 1 },
					.viewport = a_frame.area,
					.constants = ShaderBindings::Data(block),
					.debugName = "Effects11::VolumetricRays Apply" },
				a_recording);
		}

	private:
		std::shared_ptr<const RaysState> state;
	};

	// ---- Sun rays ----

	struct SunRaysBindings
	{
		SharedConstants::Bindings shared;
		org::DeclaredViewToken target, rays, depth, cloudShadows;
		bool hasRays = false, hasCloudShadows = false;
	};

	/** @brief The mask into A, the blurs A to B to A to B, or the composite adding B to kMAIN. Each reads its own SunRaysData. */
	class SunRaysPass final : public org::TypedRenderGraphPass<SunRaysPass, RaysFrame, SunRaysBindings>
	{
	public:
		SunRaysPass(std::shared_ptr<const RaysState> a_state, std::uint32_t a_pass) :
			state(std::move(a_state)), pass(a_pass) {}

		SunRaysBindings Declare(org::PassBuilder& a_builder)
		{
			const auto& s = *state;
			const bool composite = pass == ORGSunRays::kSunRaysPasses - 1;
			// The mask and the second blur write A, the other blurs write B.
			const auto& written = pass % 2 == 0 ? s.fixed->sunA : s.fixed->sunB;
			const auto& read = pass % 2 == 0 ? s.fixed->sunB : s.fixed->sunA;
			SunRaysBindings b{};
			b.shared = SharedConstants::Declare(a_builder);
			b.target = composite ? a_builder.RenderTarget(s.shape.main).View() : a_builder.RenderTarget(Slot(written)).View();
			if (pass != 0) {
				b.rays = a_builder.ShaderResource(Slot(read)).View();
				b.hasRays = true;
			}
			b.depth = Read(a_builder, s.shape.depth);
			if (pass == 0 && s.shape.cloudShadows) {
				b.cloudShadows = Read(a_builder, s.shape.cloudShadows);
				b.hasCloudShadows = true;
			}
			return b;
		}

		void Revision(std::vector<std::uint64_t>& a_out) const
		{
			FrameAnchors::RevisionOf(a_out, state.get());
			a_out.push_back(pass);
		}

		RaysFrame Prepare(const SunRaysBindings&, const org::PassPrepareContext& a_context) const
		{
			const bool composite = pass == ORGSunRays::kSunRaysPasses - 1;
			const auto target = composite ? state->shape.main : Slot(pass % 2 == 0 ? state->fixed->sunA : state->fixed->sunB);
			return { state, AreaOn(*state, target, !composite, a_context), pass };
		}

		static void Record(const SunRaysBindings& a_bindings, const RaysFrame& a_frame, org::PassRecordContext& a_recording)
		{
			const auto& s = *a_frame.state;
			const auto& programs = *s.shape.programs;
			const std::uint32_t pass = a_frame.index;
			const bool composite = pass == ORGSunRays::kSunRaysPasses - 1;
			SunRaysBlock block{};
			block.shared = SharedConstants::Index(a_recording, a_bindings.shared);
			block.sampler = s.fixed->linearSampler.Index();
			block.rays = a_bindings.hasRays ? a_recording.Index(a_bindings.rays) : 0;
			block.data = ShaderBindings::LatchOf(*s.fixed->latch, a_recording.Run(), SunOffset(pass));
			block.depth = a_recording.Index(a_bindings.depth);
			block.cloudShadows = a_bindings.hasCloudShadows ? a_recording.Index(a_bindings.cloudShadows) : 0;
			// The half-res passes write every texel. The composite adds to kMAIN.
			const RasterProgram::Colour colour{ .view = &a_bindings.target, .load = composite ? rhi::LoadOp::Load : rhi::LoadOp::DontCare };
			const auto& program = pass == 0 ? programs.sunMask : (composite ? programs.sunComposite : programs.sunBlur);
			static constexpr std::array<const char*, ORGSunRays::kSunRaysPasses> kNames{ "Effects11::SunRays Mask", "Effects11::SunRays Blur 1",
				"Effects11::SunRays Blur 2", "Effects11::SunRays Blur 3", "Effects11::SunRays Composite" };
			GatedDraw(s, kSunDraws, *program, { .colours = { &colour, 1 }, .viewport = a_frame.area, .constants = ShaderBindings::Data(block), .debugName = kNames[pass] },
				a_recording);
		}

	private:
		std::shared_ptr<const RaysState> state;
		std::uint32_t pass = 0;
	};

	// ---- Inputs and programs ----

	/** @brief The engine's depth import when it is one of the engine's, else Terrain Blending's published blended depth. */
	Source SceneDepth(ID3D11ShaderResourceView* a_view)
	{
		if (!a_view || !CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer))
			return {};
		winrt::com_ptr<ID3D11Resource> resource;
		a_view->GetResource(resource.put());
		const auto& depthStencils = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetDepthStencilData().depthStencils;
		for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL); ++i)
			// The view is DXVK's from the raw context, while a field may be a tripwire handle wrapping it.
			if (depthStencils[i].texture && RenderGraph::Engine::Tripwire::Unwrap(depthStencils[i].texture) == resource.get())
				return { FrameAnchors::EngineTexture(FrameAnchors::Depth(i)), {} };
		// By name on Terrain Blending's ORG path, since importing its export would make a second graph resource of the same image.
		const auto& graphBlending = ORGTerrainBlending::Get();
		if (a_view == graphBlending.BlendedDepthSRV(false))
			return { nullptr, std::string(ORGTerrainBlending::kBlendedDepthId) };
		if (a_view == graphBlending.BlendedDepthSRV(true))
			return { nullptr, std::string(ORGTerrainBlending::kBlendedDepth16Id) };
		return {};
	}

	using DefineList = std::vector<std::pair<std::wstring, std::wstring>>;

	/** @brief The programs add the D3D11 build's common defines themselves. */
	DefineList Defines(const std::vector<std::string>& a_names)
	{
		std::vector<std::pair<std::string, std::string>> defines;
		for (const auto& name : a_names)
			defines.emplace_back(name, "");
		return RenderGraph::AnchorPasses::Defines(defines);
	}

	/**
	* @brief The programs' descriptions, their defines resolved at setup and at each shader cache clear: CS's common defines read
	* State, which the programs lane must not. The two additive programs get kMAIN's format at each build.
	*/
	struct ProgramDescs
	{
		RasterProgram::Desc raymarch, apply, sunMask, sunBlur, sunComposite;
		ComputeProgram::Desc blurH, blurV;
	};

	RasterProgram::Desc RasterDesc(const char* a_source, const std::vector<std::string>& a_defines, std::vector<RasterProgram::Target> a_targets, std::uint32_t a_words)
	{
		RasterProgram::Desc desc{};
		desc.pixelSource = std::string(kShaderDir) + a_source;
		desc.constantWords = a_words;
		desc.defines = Defines(a_defines);
		desc.targets = std::move(a_targets);
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
		desc.vertexStageDefines = RenderGraph::ProgramBuild::WithCommonDefines(desc.defines, L"vs_6_6");
		desc.pixelStageDefines = RenderGraph::ProgramBuild::WithCommonDefines(desc.defines, L"ps_6_6");
		desc.commonDefines = false;
#endif
		return desc;
	}

	ComputeProgram::Desc ComputeDesc(const char* a_source, const std::vector<std::string>& a_defines, std::uint32_t a_words)
	{
		ComputeProgram::Desc desc{ .source = std::string(kShaderDir) + a_source, .constantWords = a_words, .defines = Defines(a_defines) };
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
		desc.defines = RenderGraph::ProgramBuild::WithCommonDefines(desc.defines, L"cs_6_6");
		desc.commonDefines = false;
#endif
		return desc;
	}

	/** @brief As Effects11::EnsureAdditiveBlendState: colour added, the target's alpha kept. */
	rhi::BlendAttachment AdditiveBlend()
	{
		rhi::BlendAttachment blend{};
		blend.enable = true;
		blend.srcColor = rhi::BlendFactor::One;
		blend.dstColor = rhi::BlendFactor::One;
		blend.colorOp = rhi::BlendOp::Add;
		blend.srcAlpha = rhi::BlendFactor::Zero;
		blend.dstAlpha = rhi::BlendFactor::One;
		blend.alphaOp = rhi::BlendOp::Add;
		blend.writeMask = static_cast<rhi::ColorWriteEnable>(rhi::ColorWriteEnable::R | rhi::ColorWriteEnable::G | rhi::ColorWriteEnable::B);
		return blend;
	}

	/**
	* @brief At setup and at each Effects11 shader cache clear. As Effects11::DrawVolumetricRays and EnsureSunRaysResources define
	* them, with CS's common defines as they are now.
	*/
	ProgramDescs ResolveDescs()
	{
		std::vector<std::string> raymarchDefines;
		if (globals::features::cloudShadows.loaded)
			raymarchDefines.emplace_back("CLOUD_SHADOWS");
		if (globals::features::terrainShadows.loaded)
			raymarchDefines.emplace_back("TERRAIN_SHADOWS");
		std::vector<std::string> maskDefines{ "MASK" };
		if (globals::features::cloudShadows.loaded)
			maskDefines.emplace_back("CLOUD_SHADOWS");
		const RasterProgram::Target half{ .format = rhi::Format::R16_Float };
		const RasterProgram::Target halfDepth{ .format = rhi::Format::R32_Float };
		// The additive targets' format is set at each build.
		const RasterProgram::Target additive{ .blend = AdditiveBlend() };
		ProgramDescs descs;
		descs.raymarch = RasterDesc("RaymarchVolumetricRaysPS.hlsl", raymarchDefines, { half, halfDepth }, ShaderBindings::Words<RaymarchBlock>());
		descs.apply = RasterDesc("ApplyVolumetricRaysPS.hlsl", {}, { additive }, ShaderBindings::Words<ApplyBlock>());
		descs.blurH = ComputeDesc("BlurVolumetricRaysCS.hlsl", { "HORIZONTAL" }, ShaderBindings::Words<BlurBlock>());
		descs.blurV = ComputeDesc("BlurVolumetricRaysCS.hlsl", {}, ShaderBindings::Words<BlurBlock>());
		descs.sunMask = RasterDesc("SunRaysPS.hlsl", maskDefines, { half }, ShaderBindings::Words<SunRaysBlock>());
		descs.sunBlur = RasterDesc("SunRaysPS.hlsl", { "BLUR" }, { half }, ShaderBindings::Words<SunRaysBlock>());
		descs.sunComposite = RasterDesc("SunRaysPS.hlsl", { "COMPOSITE" }, { additive }, ShaderBindings::Words<SunRaysBlock>());
		return descs;
	}

	/** @brief The descriptions the next build takes. Set at setup and at each shader cache clear, read by the programs lane. */
	class DescsSlot
	{
	public:
		void Set(ProgramDescs a_descs)
		{
			auto descs = std::make_shared<const ProgramDescs>(std::move(a_descs));
			std::scoped_lock lock(mutex);
			current = std::move(descs);
		}

		std::shared_ptr<const ProgramDescs> Get() const
		{
			std::scoped_lock lock(mutex);
			return current;
		}

	private:
		mutable std::mutex mutex;
		std::shared_ptr<const ProgramDescs> current;
	};

	/** @brief The programs lane. Null, logged, when one fails. */
	std::shared_ptr<const RaysPrograms> BuildPrograms(rhi::Device a_device, const ProgramDescs& a_descs, const ProgramKey& a_key)
	{
		auto programs = std::make_shared<RaysPrograms>();
		programs->mainFormat = static_cast<rhi::Format>(a_key.format);
		auto apply = a_descs.apply;
		auto composite = a_descs.sunComposite;
		apply.targets[0].format = programs->mainFormat;
		composite.targets[0].format = programs->mainFormat;
		programs->raymarch = RasterProgram::Load(a_device, a_descs.raymarch);
		programs->apply = RasterProgram::Load(a_device, apply);
		programs->blurH = ComputeProgram::Load(a_device, a_descs.blurH);
		programs->blurV = ComputeProgram::Load(a_device, a_descs.blurV);
		programs->sunMask = RasterProgram::Load(a_device, a_descs.sunMask);
		programs->sunBlur = RasterProgram::Load(a_device, a_descs.sunBlur);
		programs->sunComposite = RasterProgram::Load(a_device, composite);
		if (!programs->raymarch || !programs->apply || !programs->blurH || !programs->blurV || !programs->sunMask || !programs->sunBlur || !programs->sunComposite) {
			logger::error("[ORG] Effects11 rays: a program could not be built for kMAIN format {}", a_key.format);
			return nullptr;
		}
		return programs;
	}

	/** @brief kMAIN's size under a revision's values (Vars::WorldSize). The engine target set writes it before the first declaration. */
	RF::Vars::Extent2D DisplayOf(const RF::Inputs& a_in)
	{
		return RF::Vars::WorldSize(a_in);
	}

	/**
	* @brief The areas a revision's values give, as Effects11's Draw* calls compute them: the half-size textures from kMAIN, the rays
	* over the render size, which is the part of kMAIN the world draws in every mode.
	*/
	ORGSunRays::Sizes SizesFor(const RF::Inputs& a_in)
	{
		const auto display = DisplayOf(a_in);
		const auto render = a_in.Get(RF::Vars::RenderSize());
		ORGSunRays::Sizes sizes;
		sizes.halfTexWidth = (display.width + 1) / 2;
		sizes.halfTexHeight = (display.height + 1) / 2;
		sizes.width = render.width;
		sizes.height = render.height;
		sizes.halfWidth = (sizes.width + 1) / 2;
		sizes.halfHeight = (sizes.height + 1) / 2;
		return sizes;
	}

	/** @brief A half-size texture's description: half of kMAIN, rounded up as the D3D11 path sizes it. */
	D3D11_TEXTURE2D_DESC HalfDesc(const RF::Inputs& a_in, DXGI_FORMAT a_format, UINT a_bindFlags)
	{
		const auto display = DisplayOf(a_in);
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = (display.width + 1) / 2;
		desc.Height = (display.height + 1) / 2;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = a_format;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = a_bindFlags;
		return desc;
	}

	/** @brief As the D3D11 dispatches give them. */
	std::array<std::uint32_t, 3> BlurGroups(const ORGSunRays::Sizes& a_sizes, bool a_horizontal)
	{
		if (a_horizontal)
			return { Util::DivideRoundUp(a_sizes.halfWidth, kBlurGroupPixels), a_sizes.halfHeight, 1 };
		return { a_sizes.halfWidth, Util::DivideRoundUp(a_sizes.halfHeight, kBlurGroupPixels), 1 };
	}

	/** @brief What the last frame that wanted rays found. Not frame variables: the client's key reads it from the revision. */
	struct RaysSeen
	{
		Source depth, shadowHeights, cloudShadows;
		bool ready = false;  // every source was found, so the graph can draw

		bool operator==(const RaysSeen&) const = default;
	};

	/** @brief One frame's look at the sources, and the input that is missing (null when none is). A missing one is fatal. */
	struct Observation
	{
		RaysSeen seen;
		const char* missing = nullptr;
	};

	/** @brief kMAIN's RTV format, fixed for the session. R16G16B16A16_FLOAT when the target is unknown. */
	std::uint32_t MainFormat()
	{
		namespace Targets = RenderGraph::Engine::Targets;
		const auto format = rhi::helpers::ToRHI(Targets::ViewFormat(Targets::Colour(static_cast<std::uint32_t>(RE::RENDER_TARGETS::kMAIN), Targets::View::Rtv)));
		return static_cast<std::uint32_t>(format != rhi::Format::Unknown ? format : rhi::Format::R16G16B16A16_Float);
	}
}

struct ORGSunRays::Impl
{
	std::shared_ptr<Fixed> fixed;
	// Declared at setup and kept. A new kMAIN format or shader cache clear is a program built off the render thread.
	RF::DeclaredProgram<RaysPrograms> programs;
	// What those builds take, resolved again at each shader cache clear.
	std::shared_ptr<DescsSlot> descs;
	// Each registration's state is kept by Declare until the frames move past it.
	RF::DeclaredClientOf<const RaysState> client;
	// The sources the last frame that wanted rays found. Made before the client, whose key reads it.
	RF::Observed<RaysSeen> observed{ "Effects11.Rays.Sources" };
	// What this frame's schedule holds, found once per frame: its registration, or none while the rays' client lags.
	std::shared_ptr<const RaysState> frameState;
	bool noStage = false;  // this frame kind has no stage for the rays, so it draws none
	// Gathered by VolumetricRays and SunRays, latched by the commit of the registration the run holds.
	LatchData pending{};
	bool pendingVolumetric = false, pendingSun = false;
	std::uint32_t preparedFrame = UINT32_MAX;
	bool preparedOk = false;
	// Why a frame ran on D3D11 or drew no rays, each reason logged once.
	Util::ReasonLog frameReasons{ "[ORG] Effects11 rays" };

	/**
	* @brief The registration this frame's schedule holds, as the post chain finds its build. With none, the frame draws no rays:
	* the client lags behind a revision, or the frame kind has no stage for them. A stage that will never hold them is fatal.
	*/
	void FindHeld()
	{
		const auto held = client.Held(FrameAnchors::Anchor::PostComposite);
		// No stage of this frame kind holds the rays. Without a registration the client comes with the next revision.
		noStage = held.Reason() != FrameAnchors::Reason::Unregistered && !held.Placement().InStage();
		if (held.Lagging() && !held.Placement().MayLag())
			RenderGraph::Fatal(ORGSunRays::kName, fmt::format("the stage will never hold the rays ({})", FrameAnchors::ReasonName(held.Reason())));
		frameState = held.Shared();
	}

	/** @brief The run's values, at the areas of the registration the run holds. */
	void Commit(const std::shared_ptr<const RaysState>& a_state)
	{
		const auto& shape = a_state->shape;
		const bool volumetric = pendingVolumetric && shape.volumetric;
		const bool sun = pendingSun && shape.sun;
		pendingVolumetric = pendingSun = false;
		if (!volumetric && !sun)
			return;
		const auto& sizes = shape.sizes;
		LatchData data = pending;
		data.vl = { static_cast<std::int32_t>(sizes.halfWidth), static_cast<std::int32_t>(sizes.halfHeight), static_cast<std::int32_t>(sizes.halfWidth) - 1,
			static_cast<std::int32_t>(sizes.halfHeight) - 1 };
		// The passes draw these areas, which can be a revision behind the frame's.
		for (auto& pass : data.sun) {
			pass.uvScale = float2{ static_cast<float>(sizes.halfWidth) / static_cast<float>(sizes.halfTexWidth),
				static_cast<float>(sizes.halfHeight) / static_cast<float>(sizes.halfTexHeight) };
			pass.uvMax = float2{ (static_cast<float>(sizes.halfWidth) - 0.5f) / static_cast<float>(sizes.halfTexWidth),
				(static_cast<float>(sizes.halfHeight) - 0.5f) / static_cast<float>(sizes.halfTexHeight) };
			pass.invScreenWidth = 1.0f / (std::max)(static_cast<float>(sizes.width), 1.0f);
		}
		const auto& gate = *a_state->fixed->gate;
		a_state->fixed->latch->WriteValue(RenderGraph::RunGate::Current(), 0, data);
		if (volumetric) {
			const auto h = BlurGroups(sizes, true);
			const auto v = BlurGroups(sizes, false);
			gate.OpenDraw(kVolumetricDraws);
			gate.OpenDispatch(kBlurH, h[0], h[1], h[2]);
			gate.OpenDispatch(kBlurV, v[0], v[1], v[2]);
		}
		if (sun)
			gate.OpenDraw(kSunDraws);
	}

	/** @brief The registration for a key, when a revision starts. Its state, or null (logged) when a builder refuses a pass. */
	std::shared_ptr<const RaysState> MakeClient(const Shape& a_shape, FrameAnchors::ClientDesc& a_client)
	{
		auto state = std::make_shared<RaysState>();
		state->shape = a_shape;
		state->fixed = fixed;
		const std::shared_ptr<const RaysState> shared = state;
		const auto& f = *fixed;
		const auto& shapePrograms = *a_shape.programs;
		// The raster passes stay their own passes, since they read other clients' textures by name and the raymarch has two targets.
		AP::Builder volumetric(FrameAnchors::Anchor::PostComposite, std::string(kClientId) + ".volumetric", kVolumetricOrder, f.latch, f.gate);
		if (a_shape.volumetric) {
			volumetric.Add("raymarch", FrameAnchors::PassKind::Render, [shared] { return std::make_shared<RaymarchPass>(shared); });
			volumetric.Add(AP::Dispatch{ .name = "blur-h",
				.program = shapePrograms.blurH,
				.bindings = { Bind::Srv(Slot(f.vlScattering)), Bind::Srv(Slot(f.vlDepth)), Bind::Uav(Slot(f.vlBlur)), Bind::Latch(kVLOffset) },
				.gate = kBlurH });
			volumetric.Add(AP::Dispatch{ .name = "blur-v",
				.program = shapePrograms.blurV,
				.bindings = { Bind::Srv(Slot(f.vlBlur)), Bind::Srv(Slot(f.vlDepth)), Bind::Uav(Slot(f.vlScattering)), Bind::Latch(kVLOffset) },
				.gate = kBlurV });
			volumetric.Add("apply", FrameAnchors::PassKind::Render, [shared] { return std::make_shared<ApplyPass>(shared); });
		}
		AP::Builder sun(FrameAnchors::Anchor::PostComposite, std::string(kClientId) + ".sun", kSunRaysOrder, f.latch, f.gate);
		if (a_shape.sun) {
			static constexpr std::array<const char*, kSunRaysPasses> kSunSteps{ "mask", "blur-1", "blur-2", "blur-3", "composite" };
			for (std::uint32_t pass = 0; pass < kSunRaysPasses; ++pass)
				sun.Add(kSunSteps[pass], FrameAnchors::PassKind::Render, [shared, pass] { return std::make_shared<SunRaysPass>(shared, pass); });
		}
		for (const auto* builder : { &volumetric, &sun }) {
			if (builder->Failed()) {
				logger::error("[ORG] Effects11 rays: {}", builder->Failure());
				return nullptr;
			}
		}
		a_client.id = kClientId;
		a_client.passes = volumetric.Take();
		for (auto& pass : sun.Take())
			a_client.passes.push_back(std::move(pass));
		a_client.registerResources = [shared](org::RenderGraph& a_graph) {
			const auto& fixedState = *shared->fixed;
			if (shared->shape.volumetric)
				for (const auto* texture : { &fixedState.vlScattering, &fixedState.vlBlur, &fixedState.vlDepth })
					(*texture)->Register(a_graph);
			if (shared->shape.sun)
				for (const auto* texture : { &fixedState.sunA, &fixedState.sunB })
					(*texture)->Register(a_graph);
		};
		// The newest registration's commit runs for the one the schedule holds (it taps by id), so it commits the held state.
		// Effects the frame did not give stay closed.
		a_client.commit = [this](const FrameAnchors::Point&) {
			if (frameState)
				Commit(frameState);
		};
		a_client.sharedConstants = true;
		a_client.gates = { f.gate };
		const auto& sizes = a_shape.sizes;
		logger::info("[ORG] Effects11 rays: client for the next revision (volumetric {}, sun {}, half-res {}x{}, kMAIN format {}, terrain shadows {}, cloud "
					 "shadows {})",
			a_shape.volumetric ? "on" : "off", a_shape.sun ? "on" : "off", sizes.halfTexWidth, sizes.halfTexHeight, static_cast<std::uint32_t>(shapePrograms.mainFormat),
			a_shape.shadowHeights ? "on" : "off", a_shape.cloudShadows ? "on" : "off");
		return shared;
	}

	/** @brief The client's key for a revision's values. No client while both effects are off or the inputs are missing. */
	std::optional<Shape> KeyFor(const RF::Inputs& a_in) const
	{
		const auto toggles = a_in.Get(globals::features::effects11.raysToggles);
		Shape shape;
		shape.volumetric = (toggles & Effects11::kVolumetricRaysBit) != 0;
		shape.sun = (toggles & (Effects11::kSunRaysBit | Effects11::kMoonRaysBit)) != 0;
		if (!shape.volumetric && !shape.sun)
			return std::nullopt;
		// The inputs come from the last frame that wanted rays. Before one could read them, no rays are drawn.
		const auto* seen = observed.Get(a_in);
		if (!seen || !seen->ready || !seen->depth)
			return std::nullopt;
		// kMAIN's slot is stable for the session.
		shape.main = FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGETS::kMAIN));
		if (!shape.main)
			return std::nullopt;
		shape.programs = programs.For(a_in);
		if (!shape.programs)
			return std::nullopt;
		shape.sizes = SizesFor(a_in);
		shape.depth = seen->depth;
		shape.shadowHeights = seen->shadowHeights;
		shape.cloudShadows = seen->cloudShadows;
		return shape;
	}

	/** @brief This frame's inputs, as Effects11 binds them for its D3D11 passes. A missing one leaves the sources empty. */
	static Observation Observe()
	{
		Observation result;
		const auto missing = [&](const char* a_why) {
			result.seen = {};
			result.missing = a_why;
			return result;
		};
		auto& now = result.seen;
		if (!FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGETS::kMAIN)))
			return missing("kMAIN has no slot");
		// What CS bound at t17, resolved here rather than read back from the context.
		now.depth = SceneDepth(VanillaBinding::LastSceneDepth());
		if (!now.depth)
			return missing("the scene depth at t17 is missing or cannot be imported");
		auto& terrainShadows = globals::features::terrainShadows;
		if (terrainShadows.loaded) {
			auto* view = terrainShadows.GetShadowHeightSRV();
			const auto& graphTerrain = ORGTerrainShadows::Get();
			if (view && graphTerrain.IsActive() && view == graphTerrain.ShadowHeightSRV())
				now.shadowHeights = { nullptr, std::string(ORGTerrainShadows::kShadowHeightId) };
			// Before a heightmap there are no heights, and the shared constants turn terrain shadows off (EnableTerrainShadow), so
			// the raymarch reads nothing. Heights that are not the graph's are an error.
			if (view && !now.shadowHeights)
				return missing("Terrain Shadows' heights are not the graph's");
		}
		// Cloud Shadows publishes its occlusion cubemap at setup, for the session (ORGCloudShadows).
		if (globals::features::cloudShadows.loaded)
			now.cloudShadows = { nullptr, std::string(ORGCloudShadows::kOcclusionId) };
		now.ready = true;
		return result;
	}
};

ORGSunRays::ORGSunRays() = default;
ORGSunRays::~ORGSunRays() = default;

void ORGSunRays::Setup()
{
	auto* host = BeginSetup();
	if (!host)
		return;
	auto& effects11 = globals::features::effects11;
	auto state = std::make_unique<Impl>();
	auto fixed = std::make_shared<Fixed>();
	fixed->latch = RenderGraph::MakeLatch("cs.e11-rays.latch", static_cast<std::uint32_t>(sizeof(LatchData)));
	fixed->gate = RenderGraph::RunGate::Create("cs.e11-rays.gate", kGateEntries);
	// As Deferred::linearSampler.
	fixed->linearSampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp);
	if (!fixed->linearSampler)
		Fatal("the sampler could not be made");

	// Written and read within the frame. Declared textures keep their own memory, so Persistent. Declared on the display size and the toggles: a new size,
	// or an effect turned on or off, is a new version of the same slot, with no build.
	{
		const GraphResources::Options own{ .lifetime = GraphResources::Lifetime::Persistent };
		constexpr UINT kTarget = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		constexpr UINT kStorage = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		constexpr std::uint32_t kVolumetric = Effects11::kVolumetricRaysBit;
		constexpr std::uint32_t kSun = Effects11::kSunRaysBit | Effects11::kMoonRaysBit;
		// Each is one texel while its effect is off (the existence rule).
		const auto declare = [&](const char* a_name, std::uint32_t a_bits, DXGI_FORMAT a_format, UINT a_bind) {
			return RF::DeclareTexture2D(
				a_name, RF::DependsOn(RF::Vars::DisplaySize(), RF::Vars::RenderSize()), [a_format, a_bind](const RF::Inputs& a_in) { return HalfDesc(a_in, a_format, a_bind); }, own,
				RF::ExistsWhen(RF::DependsOn(effects11.raysToggles),
					[a_bits](const RF::Inputs& a_in) { return (a_in.Get(globals::features::effects11.raysToggles) & a_bits) != 0; }));
		};
		fixed->vlScattering = declare("Effects11::VLTexA", kVolumetric, DXGI_FORMAT_R16_FLOAT, kTarget | kStorage);
		fixed->vlBlur = declare("Effects11::VLTexB", kVolumetric, DXGI_FORMAT_R16_FLOAT, kStorage);
		fixed->vlDepth = declare("Effects11::VLDepthHalf", kVolumetric, DXGI_FORMAT_R32_FLOAT, kTarget);
		fixed->sunA = declare("Effects11::SunRaysTexA", kSun, DXGI_FORMAT_R16_FLOAT, kTarget);
		fixed->sunB = declare("Effects11::SunRaysTexB", kSun, DXGI_FORMAT_R16_FLOAT, kTarget);
		for (const auto* texture : { &fixed->vlScattering, &fixed->vlBlur, &fixed->vlDepth, &fixed->sunA, &fixed->sunB }) {
			if (!*texture || !**texture)
				Fatal("the half-res textures could not be made");
		}
	}

	// kMAIN's format is fixed for the session, so only a shader cache clear builds the programs again, on the programs lane, with
	// the descriptions ResolveDefines resolved for it. The revision that needs them starts once they are built.
	state->descs = std::make_shared<DescsSlot>();
	state->descs->Set(ResolveDescs());
	state->programs = RF::DeclareProgram("Effects11::Rays", RF::DependsOn(effects11.shaderCacheClears), [](const RF::Inputs& a_in) { return ProgramKey{ MainFormat(), a_in.Get(globals::features::effects11.shaderCacheClears) }; }, [device = org::host::Device(*host), descs = state->descs](const ProgramKey& a_key) { return BuildPrograms(device, *descs->Get(), a_key); });
	if (!state->programs)
		Fatal("the programs could not be built");
	state->fixed = fixed;

	// The client follows the sizes (its areas), the toggles and the programs' inputs. Its sources are observed.
	auto* self = state.get();
	state->client = RF::DeclareClient<Shape, const RaysState>(kClientId,
		RF::DependsOn(RF::Vars::DisplaySize(), RF::Vars::RenderSize(), effects11.raysToggles, effects11.shaderCacheClears, state->observed.Var()),
		[self](const RF::Inputs& a_in) { return self->KeyFor(a_in); },
		[self](const Shape& a_shape, FrameAnchors::ClientDesc& a_client) -> std::shared_ptr<const RaysState> { return self->MakeClient(a_shape, a_client); });
	impl = std::move(state);
	logger::info("[ORG] Effects11 rays run on the render graph; their textures, programs and client follow the frame revisions");
}

void ORGSunRays::ResolveDefines()
{
	if (impl)
		impl->descs->Set(ResolveDescs());
}

bool ORGSunRays::PrepareFrame()
{
	if (!IsActive())
		return false;
	const std::uint32_t frame = globals::state->frameCount;
	if (impl->preparedFrame == frame)
		return impl->preparedOk;
	impl->preparedFrame = frame;
	impl->pendingVolumetric = impl->pendingSun = false;

	// Not frame variables: a change of the inputs is an event, and the next revision registers the client again.
	const auto now = Impl::Observe();
	// An input the graph cannot read is fatal: D3D11 never draws the rays in graph mode.
	if (now.missing)
		Fatal(fmt::format("an input is missing: {}", now.missing));
	impl->observed.Observe(now.seen);
	impl->FindHeld();
	// No stage: no rays, as the post chain in a frame kind without a post stage.
	if (impl->noStage)
		impl->frameReasons.Report("this frame draws no rays (no stage holds them)");
	else if (!impl->frameState)
		impl->frameReasons.Report("this frame draws no rays (the client lags behind a revision)");
	impl->preparedOk = true;
	return true;
}

bool ORGSunRays::VolumetricRays(const Sizes&)
{
	if (!PrepareFrame())
		return false;
	// The schedule's registration decides. One without the effect, or none while the client lags, draws nothing this frame.
	if (impl->frameState && impl->frameState->shape.volumetric)
		impl->pendingVolumetric = true;
	return true;
}

bool ORGSunRays::SunRays(const Sizes&, const std::array<Effects11::SunRaysData, kSunRaysPasses>& a_passes)
{
	if (!PrepareFrame())
		return false;
	if (impl->frameState && impl->frameState->shape.sun) {
		impl->pending.sun = a_passes;
		impl->pendingSun = true;
	}
	return true;
}

