#include "SceneRenderer/EngineAccess/Family/EngineDrawProgram.h"
#include "Utils/Zones.h"

#include "EnginePorts/Pipeline/Descriptions.h"
#include "EnginePorts/Pipeline/StateConversion.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "SceneRenderer/Gpu/BuildExecutor.h"
#include "SceneRenderer/Gpu/KeyLists.h"
#include "ShaderCache.h"
#include "ShaderTools/StartupStages.h"
#include "Utils/Hash.h"
#include "Utils/Logging.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <format>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <tuple>

namespace SceneRenderer::Family
{
	namespace Pipeline = ::RenderGraph::Engine::Pipeline;
	namespace ProgramsDetail = ::RenderGraph::Programs;

	namespace
	{
		// A line is the family's tag, a tab, then the key's words.
		constexpr std::size_t kKeyWords = 6 + 4 + kBlendWords + kDepthStencilWords + kRasterWords;
		constexpr std::wstring_view kManifestFile = L"engine-draw-programs.txt";

		/** @brief Without spaces or tabs. */
		std::string TagOf(std::string_view a_family)
		{
			std::string tag(a_family);
			std::ranges::replace(tag, ' ', '-');
			std::ranges::replace(tag, '\t', '-');
			return tag;
		}

		std::uint32_t Bits(float a_value) { return std::bit_cast<std::uint32_t>(a_value); }
		float Float(std::uint32_t a_value) { return std::bit_cast<float>(a_value); }

		void EncodeBlend(const D3D11_BLEND_DESC& a_desc, std::array<std::uint32_t, kBlendWords>& a_out)
		{
			a_out[0] = a_desc.AlphaToCoverageEnable ? 1 : 0;
			a_out[1] = a_desc.IndependentBlendEnable ? 1 : 0;
			for (std::size_t i = 0; i < 8; ++i) {
				const auto& t = a_desc.RenderTarget[i];
				auto* w = &a_out[2 + i * 8];
				w[0] = t.BlendEnable ? 1 : 0;
				w[1] = t.SrcBlend;
				w[2] = t.DestBlend;
				w[3] = t.BlendOp;
				w[4] = t.SrcBlendAlpha;
				w[5] = t.DestBlendAlpha;
				w[6] = t.BlendOpAlpha;
				w[7] = t.RenderTargetWriteMask;
			}
		}

		D3D11_BLEND_DESC DecodeBlend(const std::array<std::uint32_t, kBlendWords>& a_words)
		{
			D3D11_BLEND_DESC desc{};
			desc.AlphaToCoverageEnable = a_words[0] != 0;
			desc.IndependentBlendEnable = a_words[1] != 0;
			for (std::size_t i = 0; i < 8; ++i) {
				auto& t = desc.RenderTarget[i];
				const auto* w = &a_words[2 + i * 8];
				t.BlendEnable = w[0] != 0;
				t.SrcBlend = static_cast<D3D11_BLEND>(w[1]);
				t.DestBlend = static_cast<D3D11_BLEND>(w[2]);
				t.BlendOp = static_cast<D3D11_BLEND_OP>(w[3]);
				t.SrcBlendAlpha = static_cast<D3D11_BLEND>(w[4]);
				t.DestBlendAlpha = static_cast<D3D11_BLEND>(w[5]);
				t.BlendOpAlpha = static_cast<D3D11_BLEND_OP>(w[6]);
				t.RenderTargetWriteMask = static_cast<UINT8>(w[7]);
			}
			return desc;
		}

		void EncodeDepthStencil(const D3D11_DEPTH_STENCIL_DESC& a_desc, std::array<std::uint32_t, kDepthStencilWords>& a_out)
		{
			a_out = { static_cast<std::uint32_t>(a_desc.DepthEnable ? 1 : 0), static_cast<std::uint32_t>(a_desc.DepthWriteMask), static_cast<std::uint32_t>(a_desc.DepthFunc),
				static_cast<std::uint32_t>(a_desc.StencilEnable ? 1 : 0), a_desc.StencilReadMask, a_desc.StencilWriteMask,
				static_cast<std::uint32_t>(a_desc.FrontFace.StencilFailOp), static_cast<std::uint32_t>(a_desc.FrontFace.StencilDepthFailOp),
				static_cast<std::uint32_t>(a_desc.FrontFace.StencilPassOp), static_cast<std::uint32_t>(a_desc.FrontFace.StencilFunc),
				static_cast<std::uint32_t>(a_desc.BackFace.StencilFailOp), static_cast<std::uint32_t>(a_desc.BackFace.StencilDepthFailOp),
				static_cast<std::uint32_t>(a_desc.BackFace.StencilPassOp), static_cast<std::uint32_t>(a_desc.BackFace.StencilFunc) };
		}

		D3D11_DEPTH_STENCIL_DESC DecodeDepthStencil(const std::array<std::uint32_t, kDepthStencilWords>& a_words)
		{
			D3D11_DEPTH_STENCIL_DESC desc{};
			desc.DepthEnable = a_words[0] != 0;
			desc.DepthWriteMask = static_cast<D3D11_DEPTH_WRITE_MASK>(a_words[1]);
			desc.DepthFunc = static_cast<D3D11_COMPARISON_FUNC>(a_words[2]);
			desc.StencilEnable = a_words[3] != 0;
			desc.StencilReadMask = static_cast<UINT8>(a_words[4]);
			desc.StencilWriteMask = static_cast<UINT8>(a_words[5]);
			desc.FrontFace = { static_cast<D3D11_STENCIL_OP>(a_words[6]), static_cast<D3D11_STENCIL_OP>(a_words[7]), static_cast<D3D11_STENCIL_OP>(a_words[8]),
				static_cast<D3D11_COMPARISON_FUNC>(a_words[9]) };
			desc.BackFace = { static_cast<D3D11_STENCIL_OP>(a_words[10]), static_cast<D3D11_STENCIL_OP>(a_words[11]), static_cast<D3D11_STENCIL_OP>(a_words[12]),
				static_cast<D3D11_COMPARISON_FUNC>(a_words[13]) };
			return desc;
		}

		void EncodeRaster(const D3D11_RASTERIZER_DESC& a_desc, std::array<std::uint32_t, kRasterWords>& a_out)
		{
			a_out = { static_cast<std::uint32_t>(a_desc.FillMode), static_cast<std::uint32_t>(a_desc.CullMode), static_cast<std::uint32_t>(a_desc.FrontCounterClockwise ? 1 : 0),
				static_cast<std::uint32_t>(a_desc.DepthBias), Bits(a_desc.DepthBiasClamp), Bits(a_desc.SlopeScaledDepthBias),
				static_cast<std::uint32_t>(a_desc.DepthClipEnable ? 1 : 0), static_cast<std::uint32_t>(a_desc.ScissorEnable ? 1 : 0),
				static_cast<std::uint32_t>(a_desc.MultisampleEnable ? 1 : 0), static_cast<std::uint32_t>(a_desc.AntialiasedLineEnable ? 1 : 0) };
		}

		D3D11_RASTERIZER_DESC DecodeRaster(const std::array<std::uint32_t, kRasterWords>& a_words)
		{
			D3D11_RASTERIZER_DESC desc{};
			desc.FillMode = static_cast<D3D11_FILL_MODE>(a_words[0]);
			desc.CullMode = static_cast<D3D11_CULL_MODE>(a_words[1]);
			desc.FrontCounterClockwise = a_words[2] != 0;
			desc.DepthBias = static_cast<INT>(a_words[3]);
			desc.DepthBiasClamp = Float(a_words[4]);
			desc.SlopeScaledDepthBias = Float(a_words[5]);
			desc.DepthClipEnable = a_words[6] != 0;
			desc.ScissorEnable = a_words[7] != 0;
			desc.MultisampleEnable = a_words[8] != 0;
			desc.AntialiasedLineEnable = a_words[9] != 0;
			return desc;
		}

		std::vector<std::uint32_t> WordsOf(const ProgramKey& a_key)
		{
			std::vector<std::uint32_t> words{ a_key.descriptor, static_cast<std::uint32_t>(a_key.defineStage), a_key.variant, a_key.hasDepth, a_key.depthFormat,
				a_key.maskedTargets };
			words.insert(words.end(), a_key.colourFormats.begin(), a_key.colourFormats.end());
			words.insert(words.end(), a_key.blend.begin(), a_key.blend.end());
			words.insert(words.end(), a_key.depthStencil.begin(), a_key.depthStencil.end());
			words.insert(words.end(), a_key.raster.begin(), a_key.raster.end());
			return words;
		}

		/** @brief So log lines tell keys of one descriptor apart. */
		std::uint32_t HashOf(const ProgramKey& a_key)
		{
			Util::Fnv1a32 hash;
			for (const auto word : WordsOf(a_key))
				hash.Mix(word);
			return hash.Value();
		}

		/** @brief Nothing for a malformed line. */
		std::optional<ProgramKey> KeyOf(std::span<const std::uint32_t> a_words)
		{
			if (a_words.size() != kKeyWords || a_words[1] > static_cast<std::uint32_t>(DefineStage::Pixel) || a_words[3] > 1)
				return std::nullopt;
			ProgramKey key{};
			key.descriptor = a_words[0];
			key.defineStage = static_cast<DefineStage>(a_words[1]);
			key.variant = a_words[2];
			key.hasDepth = a_words[3];
			key.depthFormat = a_words[4];
			key.maskedTargets = a_words[5];
			auto at = a_words.begin() + 6;
			const auto take = [&](auto& a_array) {
				std::copy_n(at, a_array.size(), a_array.begin());
				at += a_array.size();
			};
			take(key.colourFormats);
			take(key.blend);
			take(key.depthStencil);
			take(key.raster);
			return key;
		}

		/** @brief The keys sessions drew with, by family tag. */
		org::services::KeyList& Manifest()
		{
			static auto& manifest = MakeKeyList(kManifestFile, "engine draw program manifest");
			return manifest;
		}

		/** @brief A family's keys, the shipped ones too. */
		std::set<ProgramKey> ListedKeys(const std::string& a_tag)
		{
			static const auto shipped = ShippedKeys(kManifestFile, "shipped engine draw program manifest");
			std::set<ProgramKey> keys;
			for (const auto& lines : { Manifest().Keys(), shipped })
				if (const auto found = lines.find(a_tag); found != lines.end())
					for (const auto& words : found->second)
						if (const auto key = KeyOf(words))
							keys.insert(*key);
			return keys;
		}
	}

	struct EngineDrawPrograms::Impl
	{
		std::string family;
		std::string tag;
		ProgramSource source;
		// The failure of a build no draw needs yet, handed back in place of a program so the program service does not end the session.
		struct BuildFailure
		{
			std::string why;
			std::atomic<bool> superseded{ false };  // a later rebuild of the key took its place, so a build still queued does nothing
		};
		// A slot is null when the key has no ORG form, and a failure is null for a key a draw asked for.
		struct Build
		{
			std::shared_ptr<org::services::ProgramSlot> slot;
			std::shared_ptr<BuildFailure> failure;

			bool Failed() const { return failure && slot->program == failure; }
		};
		// Posted on the render thread.
		mutable std::mutex mutex;
		std::map<ProgramKey, Build> entries;
		// With the defines as they are now (RebuildAll). The entry draws its previous program until its rebuild is done, or on when that fails.
		std::map<ProgramKey, Build> rebuilds;
		std::atomic<bool> stale{ false };       // RebuildAll asked for rebuilds, posted on the render thread at the next Get or Epoch
		std::atomic<bool> rebuilding{ false };  // rebuilds is not empty
		std::atomic<std::uint64_t> epoch{ 0 };
		std::atomic<std::uint64_t> stillBuilding{ 0 };  // draws that found their program still building
		std::set<StageRequest> stages;                  // each request is queued once; under StageRegistry::mutex

		Impl(std::string a_family, ProgramSource a_source) :
			family(std::move(a_family)), tag(TagOf(family)), source(std::move(a_source)) {}

		/** @brief The descriptors' defines follow from the type, so no engine shader object is needed. */
		RE::BSShader::Type ShaderType() const { return static_cast<RE::BSShader::Type>(source.shaderType); }

		/** @brief For both stages, without VSHADER and PSHADER, plus the variant's. */
		Defines DefinesOf(std::uint32_t a_descriptor, DefineStage a_stage, std::uint32_t a_variant) const
		{
			Defines defines;
			const auto stage = a_stage == DefineStage::Vertex ? SIE::ShaderClass::Vertex : SIE::ShaderClass::Pixel;
			for (const auto& [name, value] : SIE::GetCompileDefines(ShaderType(), stage, a_descriptor)) {
				if (name == "VSHADER" || name == "PSHADER")
					continue;
				defines.emplace_back(std::wstring(name.begin(), name.end()), std::wstring(value.begin(), value.end()));
			}
			if (source.variantDefines) {
				auto own = source.variantDefines(a_variant);
				defines.insert(defines.end(), own.begin(), own.end());
			}
			return defines;
		}

		/** @brief Without targets or states. */
		RasterProgram::Desc StageDescOf(std::uint32_t a_descriptor, DefineStage a_stage, std::uint32_t a_variant) const
		{
			RasterProgram::Desc desc{};
			desc.pixelSource = source.source;
			desc.vertexSource = source.source;
			desc.languageVersion = source.languageVersion;
			desc.constantWords = source.constantWords;
			desc.defines = DefinesOf(a_descriptor, a_stage, a_variant);
			return desc;
		}

		/** @brief Render thread. Nothing, with a_why set, when the key has no ORG form. */
		std::optional<RasterProgram::Desc> DescOf(const ProgramKey& a_key, std::string& a_why) const
		{
			const auto blendDesc = DecodeBlend(a_key.blend);
			rhi::BlendState blend{};
			std::string error;
			if (!Pipeline::BlendFromD3D11(blendDesc, blend, error)) {
				a_why = std::format("its blend state has no ORG form ({})", error);
				return std::nullopt;
			}
			if (Pipeline::UsesDualSource(blendDesc)) {
				a_why = "its blend state reads a second source";
				return std::nullopt;
			}
			if (!a_key.colourFormats[0] && !a_key.depthFormat) {
				a_why = "no target";
				return std::nullopt;
			}
			auto desc = StageDescOf(a_key.descriptor, a_key.defineStage, a_key.variant);
			for (std::size_t i = 0; i < a_key.colourFormats.size() && a_key.colourFormats[i]; ++i) {
				auto attachment = blend.attachments[blend.independentBlend ? i : 0];
				if ((a_key.maskedTargets >> i) & 1)
					attachment.writeMask = static_cast<rhi::ColorWriteEnable>(0);
				desc.targets.push_back({ .format = static_cast<rhi::Format>(a_key.colourFormats[i]), .blend = attachment });
			}
			desc.alphaToCoverage = blend.alphaToCoverage;
			if (a_key.hasDepth) {
				desc.depth = Pipeline::DepthStencilFromD3D11(DecodeDepthStencil(a_key.depthStencil));
				desc.depthFormat = static_cast<rhi::Format>(a_key.depthFormat);
			}
			desc.raster = Pipeline::RasterFromD3D11(DecodeRaster(a_key.raster));
			ProgramsDetail::ResolveDefines(desc);
			return desc;
		}

		std::string LabelOf(const ProgramKey& a_key) const
		{
			return std::format("{}: descriptor {:#x} variant {} key {:08x}", family, a_key.descriptor, a_key.variant, HashOf(a_key));
		}

		/**
		 * @brief Render thread. Null, with a_why set, when the key has no ORG form. The build gates no revision, since draws find it by key. A
		 * failed one is fatal at the next revision start (Programs::Collect). The manifest lists the key once its program is built, so a key
		 * that ends the session is not built again at the next start.
		 */
		std::shared_ptr<org::services::ProgramSlot> Queue(const ProgramKey& a_key, std::string& a_why) const
		{
			auto desc = DescOf(a_key, a_why);
			if (!desc)
				return nullptr;
			return ProgramsDetail::Service().Queue(LabelOf(a_key), [desc = std::move(*desc), key = a_key, tag = tag]() -> std::shared_ptr<const void> {
				auto program = ProgramsDetail::Load(desc);
				if (program)
					Manifest().Record(tag, WordsOf(key));
				return program; }, false);
		}

		/**
		 * @brief Queue for a key no draw needs a new program of yet: a rebuild, or one only the manifest lists. A failed build hands back its
		 * BuildFailure, so the session goes on. a_onFailure runs on the build's thread.
		 */
		Build QueueOptional(const ProgramKey& a_key, std::string& a_why, std::function<void(const std::string&)> a_onFailure = {}) const
		{
			auto desc = DescOf(a_key, a_why);
			if (!desc)
				return {};
			auto failure = std::make_shared<BuildFailure>();
			auto slot = ProgramsDetail::Service().Queue(LabelOf(a_key), [desc = std::move(*desc), failure, onFailure = std::move(a_onFailure)]() -> std::shared_ptr<const void> {
				if (failure->superseded.load(std::memory_order_acquire))
					return failure;
				try {
					if (auto program = ProgramsDetail::Load(desc))
						return program;
					failure->why = "its build returned nothing (the error logged above has the compiler's messages)";
				} catch (const std::exception& e) {
					failure->why = e.what();
				}
				if (onFailure)
					onFailure(failure->why);
				return failure; }, false);
			return { std::move(slot), std::move(failure) };
		}

		/**
		 * @brief Render thread. Every key seen so far, since a shader cache reload can change the defines a key compiles with (Effects 11's
		 * EFFECTS11, the user's shader defines).
		 */
		void PostRebuilds()
		{
			std::vector<ProgramKey> keys;
			{
				std::scoped_lock lock(mutex);
				keys.reserve(entries.size());
				for (const auto& [key, build] : entries)
					keys.push_back(key);
			}
			for (const auto& key : keys) {
				std::string why;
				auto rebuild = QueueOptional(key, why);
				std::scoped_lock lock(mutex);
				if (const auto older = rebuilds.find(key); older != rebuilds.end() && older->second.failure)
					older->second.failure->superseded.store(true, std::memory_order_release);
				rebuilds.insert_or_assign(key, std::move(rebuild));
				rebuilding.store(true, std::memory_order_release);
			}
			epoch.fetch_add(1, std::memory_order_acq_rel);
			logger::info(
				"[DCLF] {}: {} programs rebuild on the program service with the current shader defines; each draws with its previous "
				"program until then",
				family, keys.size());
		}

		void PostRebuildsIfStale()
		{
			if (stale.exchange(false, std::memory_order_acq_rel) && ProgramsDetail::Available())
				PostRebuilds();
		}

		/**
		 * @brief Under mutex. Moves a finished rebuild into its entry, also a null one (no ORG form with the new defines). A failed one is
		 * dropped and the entry keeps its previous program. The family's first failure is logged, the rest are counted (ReasonLog).
		 */
		void TakeRebuild(std::map<ProgramKey, Build>::iterator a_rebuilt)
		{
			auto& rebuild = a_rebuilt->second;
			if (rebuild.slot && !rebuild.slot->done.load(std::memory_order_acquire))
				return;
			if (rebuild.slot && rebuild.Failed()) {
				static Util::ReasonLog failures("[DCLF] engine draw programs: a rebuild after a shader cache reload failed; the previous program keeps drawing",
					spdlog::level::err);
				failures.Report(family, std::format("first {}: {}", rebuild.slot->label, rebuild.failure->why));
			} else {
				entries.insert_or_assign(a_rebuilt->first, std::move(rebuild));
			}
			rebuilds.erase(a_rebuilt);
			epoch.fetch_add(1, std::memory_order_acq_rel);
			if (rebuilds.empty())
				rebuilding.store(false, std::memory_order_release);
		}
	};

	namespace
	{
		/** @brief The families QueueStartupStages serves, registered at install. */
		struct StageRegistry
		{
			std::mutex mutex;
			std::vector<EngineDrawPrograms::Impl*> families;
		};

		StageRegistry& Stages()
		{
			static StageRegistry registry;
			return registry;
		}

		/** @brief A StartupStages ask. The defines are read here, and the compile runs in the build pump, since it blocks. */
		void RequestStages(const EngineDrawPrograms::Impl& a_impl, const StageRequest& a_request)
		{
			auto desc = a_impl.StageDescOf(a_request.descriptor, a_request.stage, a_request.variant);
			ProgramsDetail::ResolveDefines(desc);
			StartupStages::Begin();
			(void)BuildSubmitter(BuildKind::Stage)([desc = std::move(desc), name = std::format("{} descriptor {:#x} variant {}", a_impl.family, a_request.descriptor, a_request.variant)] {
				const SKSE::stl::scope_exit ended([]() noexcept { StartupStages::End(); });
				if (!RasterProgram::CompileStages(desc)) {
					static Util::ReasonLog failures("[DCLF] engine draw programs: a stage precompile failed", spdlog::level::warn);
					failures.Report(name);
				}
			});
		}
	}

	bool DescribeStates(ProgramKey& a_key, ID3D11BlendState* a_blend, ID3D11DepthStencilState* a_depthStencil, ID3D11RasterizerState* a_raster)
	{
		DCLF_ZONE("CS.DCLF.Family.DescribeStates");
		const auto blend = a_blend ? Pipeline::FindBlend(a_blend) : nullptr;
		const auto raster = a_raster ? Pipeline::FindRaster(a_raster) : nullptr;
		if (!blend || !raster)
			return false;
		EncodeBlend(blend->d3d, a_key.blend);
		EncodeRaster(raster->d3d, a_key.raster);
		a_key.hasDepth = 0;
		a_key.depthStencil = {};
		if (a_depthStencil) {
			const auto depthStencil = Pipeline::FindDepthStencil(a_depthStencil);
			if (!depthStencil)
				return false;
			a_key.hasDepth = 1;
			EncodeDepthStencil(depthStencil->d3d, a_key.depthStencil);
		}
		return true;
	}

	void SetAlphaOver(ProgramKey& a_key, std::uint32_t a_sourceAlpha)
	{
		D3D11_BLEND_DESC desc{};
		desc.RenderTarget[0] = { TRUE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, static_cast<D3D11_BLEND>(a_sourceAlpha), D3D11_BLEND_INV_SRC_ALPHA,
			D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL };
		EncodeBlend(desc, a_key.blend);
	}

	EngineDrawPrograms::EngineDrawPrograms(std::string a_family, ProgramSource a_source) :
		impl(std::make_unique<Impl>(std::move(a_family), std::move(a_source)))
	{
		auto& registry = Stages();
		std::scoped_lock lock(registry.mutex);
		registry.families.push_back(impl.get());
	}

	EngineDrawPrograms::~EngineDrawPrograms()
	{
		auto& registry = Stages();
		std::scoped_lock lock(registry.mutex);
		std::erase(registry.families, impl.get());
	}

	EngineDrawPrograms::Counts EngineDrawPrograms::ProgramCounts()
	{
		Counts counts;
		auto& registry = Stages();
		std::scoped_lock lock(registry.mutex);
		for (auto* family : registry.families) {
			std::scoped_lock entries(family->mutex);
			for (const auto& [key, build] : family->entries)
				if (build.slot) {
					++counts.requested;
					counts.done += build.slot->done.load(std::memory_order_acquire) ? 1u : 0u;
				}
		}
		return counts;
	}

	std::shared_ptr<const RasterProgram> EngineDrawPrograms::Get(const ProgramKey& a_key, bool* a_building)
	{
		if (a_building)
			*a_building = false;
		impl->PostRebuildsIfStale();
		{
			std::scoped_lock lock(impl->mutex);
			// A rebuild still in flight leaves the entry drawing.
			if (const auto rebuilt = impl->rebuilds.find(a_key); rebuilt != impl->rebuilds.end())
				impl->TakeRebuild(rebuilt);
			if (const auto found = impl->entries.find(a_key); found != impl->entries.end()) {
				const auto& slot = found->second.slot;
				// No ORG form, logged when the key was first seen.
				if (!slot)
					return nullptr;
				if (slot->done.load(std::memory_order_acquire)) {
					// Nothing else draws it.
					if (found->second.Failed())
						::RenderGraph::Fatal("Programs", std::format("{} could not be built: {}", slot->label, found->second.failure->why));
					return std::static_pointer_cast<const RasterProgram>(slot->program);
				}
				// Never waited for. Setup builds the manifest's keys, so only a key first seen after it gets here.
				if (a_building)
					*a_building = true;
				if (impl->stillBuilding.fetch_add(1, std::memory_order_relaxed) == 0)
					logger::info(
						"[DCLF] {}: a draw found its program for descriptor {:#x} still building on the program service; such draws are left out "
						"until it is built (counted)",
						impl->family, a_key.descriptor);
				return nullptr;
			}
		}
		if (!ProgramsDetail::Available())
			return nullptr;
		std::string why;
		auto slot = impl->Queue(a_key, why);
		const bool posted = slot != nullptr;
		{
			std::scoped_lock lock(impl->mutex);
			impl->entries.emplace(a_key, Impl::Build{ std::move(slot), nullptr });
		}
		if (!posted) {
			logger::warn("[DCLF] {}: the program for descriptor {:#x} (variant {}) cannot be built: {}", impl->family, a_key.descriptor,
				a_key.variant, why);
			return nullptr;
		}
		logger::warn(
			"[DCLF] {}: the program for descriptor {:#x} (variant {}, key {:08x}) was not prebuilt: it builds on the program service and its draws are "
			"left out until then; the manifest lists it once it is built",
			impl->family, a_key.descriptor, a_key.variant, HashOf(a_key));
		if (a_building)
			*a_building = true;
		return nullptr;
	}

	std::uint64_t EngineDrawPrograms::Epoch()
	{
		impl->PostRebuildsIfStale();
		if (!impl->rebuilding.load(std::memory_order_acquire))
			return impl->epoch.load(std::memory_order_acquire);
		std::scoped_lock lock(impl->mutex);
		for (auto it = impl->rebuilds.begin(); it != impl->rebuilds.end();) {
			const auto next = std::next(it);
			impl->TakeRebuild(it);
			it = next;
		}
		// A program Get returns now may be replaced at any later call, so it must not be kept.
		return impl->rebuilds.empty() ? impl->epoch.load(std::memory_order_acquire) : impl->epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
	}

	void EngineDrawPrograms::Prebuild()
	{
		if (!ProgramsDetail::Available())
			return;
		const auto keys = ListedKeys(impl->tag);
		std::size_t queued = 0, refused = 0, dropped = 0;
		// A manifest from an older build can list a descriptor the family no longer builds.
		const auto stillBuilt = [&](std::uint32_t a_descriptor) {
			if (!impl->source.stagesOf)
				return true;
			std::vector<StageRequest> requests;
			impl->source.stagesOf(true, a_descriptor, requests);
			impl->source.stagesOf(false, a_descriptor, requests);
			return std::ranges::any_of(requests, [&](const StageRequest& a_request) { return a_request.descriptor == a_descriptor; });
		};
		for (const auto& key : keys) {
			{
				std::scoped_lock lock(impl->mutex);
				if (impl->entries.contains(key))
					continue;
			}
			if (!stillBuilt(key.descriptor)) {
				++dropped;
				continue;
			}
			std::string why;
			// No draw needs it yet, so a failure drops it from the local manifest. The session ends only once a draw asks for it (Get). One the
			// shipped manifest lists is tried again at the next start, since a driver update may build it.
			auto build = impl->QueueOptional(key, why, [key, tag = impl->tag, label = impl->LabelOf(key)](const std::string& a_failure) {
				Manifest().Forget(tag, WordsOf(key));
				logger::warn("[DCLF] {} of the program manifest could not be built and is dropped from it: {}", label, a_failure);
			});
			(build.slot ? queued : refused) += 1;
			std::scoped_lock lock(impl->mutex);
			impl->entries.emplace(key, std::move(build));
		}
		logger::info("[DCLF] {}: {} programs from the manifest queued on the program service{}{}", impl->family, queued,
			refused ? std::format(" ({} listed keys have no ORG form)", refused) : std::string(),
			dropped ? std::format(" ({} listed keys are descriptors the family no longer builds)", dropped) : std::string());
	}

	void RebuildAll()
	{
		auto& registry = Stages();
		std::scoped_lock lock(registry.mutex);
		for (auto* family : registry.families)
			family->stale.store(true, std::memory_order_release);
	}

	void QueueStartupStages(const RE::BSShader& a_shader, bool a_pixel, std::uint32_t a_descriptor)
	{
		auto& registry = Stages();
		std::scoped_lock lock(registry.mutex);
		for (auto* family : registry.families) {
			if (family->source.shaderType != static_cast<std::uint32_t>(a_shader.shaderType.underlying()) || !family->source.stagesOf)
				continue;
			std::vector<StageRequest> requests;
			family->source.stagesOf(a_pixel, a_descriptor, requests);
			for (const auto& request : requests) {
				if (family->stages.insert(request).second)
					StartupStages::Queue([family, request] { RequestStages(*family, request); });
			}
		}
	}
}
