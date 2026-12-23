// The engine draw families' programs.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Utils/Zones.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawProgram.h"

#include "EnginePorts/Pipeline/Descriptions.h"
#include "EnginePorts/Pipeline/StateConversion.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "ShaderCache.h"
#include "Utils/Logging.h"
#include "Utils/SharedShaderStore.h"
#include "Utils/Switches.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <charconv>
#include <filesystem>
#include <format>
#include <functional>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <tuple>

namespace SceneRenderer::Family
{
	namespace Pipeline = ::RenderGraph::Engine::Pipeline;
	namespace ProgramsDetail = ::RenderGraph::Programs;
	namespace Service = ::RenderGraph::Programs::Detail;

	namespace
	{
		/** @brief The manifest of keys sessions drew with, in the store's folder. The store and the old-cache cleanup leave it alone. */
		std::filesystem::path ManifestPath()
		{
			return std::filesystem::path(L"Data/ShaderCache") / ::Util::kShaderStoreDirName / L"engine-draw-programs.txt";
		}
		/** @brief The read-only copy the package ships, read with the local one so a first run prebuilds the keys our runs drew. */
		std::filesystem::path ShippedManifestPath()
		{
			return std::filesystem::path(L"Data/ShaderCache") / ::Util::kShippedCacheDirName / L"engine-draw-programs.txt";
		}
		// A line is the family's tag, a tab, then the key's words.
		constexpr std::size_t kKeyWords = 6 + 4 + kBlendWords + kDepthStencilWords + kRasterWords;
		// Cap the keys per family, so a broken file or a mod changing states every frame cannot make startup build without bound.
		constexpr std::size_t kMaxManifestKeys = 4096;

		/** @brief The family's name as a manifest tag, with no spaces or tabs. */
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

		/** @brief A key as the manifest's words. */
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

		/** @brief A short hash of a key's words, so log lines tell keys of one descriptor apart. */
		std::uint32_t HashOf(const ProgramKey& a_key)
		{
			std::uint32_t hash = 2166136261u;
			for (const auto word : WordsOf(a_key))
				hash = (hash ^ word) * 16777619u;
			return hash;
		}

		/** @brief A key from the manifest's words, or nothing for a malformed line. */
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

		/** @brief The keys sessions drew with, by family tag. Loaded once, saved on the build thread when a key is added. */
		class Manifest
		{
		public:
			static Manifest& Get()
			{
				static Manifest manifest;
				return manifest;
			}

			/** @brief The keys listed for a_tag. */
			std::vector<ProgramKey> Of(const std::string& a_tag)
			{
				std::scoped_lock lock(mutex);
				LoadOnce();
				const auto found = keys.find(a_tag);
				return found == keys.end() ? std::vector<ProgramKey>{} : std::vector<ProgramKey>(found->second.begin(), found->second.end());
			}

			/** @brief Lists a_key for a_tag. True when it was new, so the caller saves. */
			bool Add(const std::string& a_tag, const ProgramKey& a_key)
			{
				std::scoped_lock lock(mutex);
				LoadOnce();
				auto& set = keys[a_tag];
				if (set.size() < kMaxManifestKeys)
					return set.insert(a_key).second;
				if (set.contains(a_key) || !full.insert(a_tag).second)
					return false;
				logger::warn("[DCLF] {}: the program manifest holds {} keys, its most; a program past them builds at its first draw in every session", a_tag,
					kMaxManifestKeys);
				return false;
			}

			/** @brief Drops a_key from a_tag's keys. True when it was listed, so the caller saves. */
			bool Remove(const std::string& a_tag, const ProgramKey& a_key)
			{
				std::scoped_lock lock(mutex);
				const auto found = keys.find(a_tag);
				return found != keys.end() && found->second.erase(a_key) != 0;
			}

			/** @brief Writes every key to a temporary file, then renames it over the manifest. One save at a time: the pool runs jobs at once. */
			void Save()
			{
				std::scoped_lock saving(saveMutex);
				std::string text;
				{
					std::scoped_lock lock(mutex);
					for (const auto& [tag, set] : keys)
						for (const auto& key : set) {
							text += tag;
							text += '\t';
							for (const auto word : WordsOf(key))
								text += std::format("{} ", word);
							text += '\n';
						}
				}
				std::error_code ec;
				const std::filesystem::path path = ManifestPath();
				std::filesystem::create_directories(path.parent_path(), ec);
				auto temporary = path;
				temporary += L".tmp";
				{
					std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
					if (!out) {
						logger::warn("[DCLF] engine draw programs: the manifest could not be written ({})", Util::WStringToString(temporary.wstring()));
						return;
					}
					out << text;
				}
				std::filesystem::rename(temporary, path, ec);
				if (ec)
					logger::warn("[DCLF] engine draw programs: the manifest could not be replaced: {}", ec.message());
			}

		private:
			/**
			 * @brief Reads the local manifest and the shipped one once, skipping malformed lines. The shipped keys join the local
			 * ones, so the next save lists them locally too.
			 */
			void LoadOnce()
			{
				if (loaded)
					return;
				loaded = true;
				Read(ManifestPath(), "the manifest");
				Read(ShippedManifestPath(), "the shipped manifest");
			}

			void Read(const std::filesystem::path& a_path, std::string_view a_label)
			{
				std::ifstream in{ a_path };
				if (!in)
					return;
				std::string line;
				std::size_t read = 0, skipped = 0;
				while (std::getline(in, line)) {
					const auto tab = line.find('\t');
					if (tab == std::string::npos || tab == 0) {
						skipped += !line.empty();
						continue;
					}
					std::vector<std::uint32_t> words;
					std::istringstream stream(line.substr(tab + 1));
					std::string token;
					bool ok = true;
					while (ok && stream >> token) {
						std::uint32_t value = 0;
						const auto result = std::from_chars(token.data(), token.data() + token.size(), value);
						ok = result.ec == std::errc{} && result.ptr == token.data() + token.size();
						words.push_back(value);
					}
					const auto key = ok ? KeyOf(words) : std::nullopt;
					auto& set = keys[line.substr(0, tab)];
					if (!key || set.size() >= kMaxManifestKeys) {
						++skipped;
						continue;
					}
					// A key the local manifest listed already is not counted again.
					read += set.insert(*key).second ? 1u : 0u;
				}
				logger::info("[DCLF] engine draw programs: {} lists {} new keys{}", a_label, read, skipped ? std::format(" ({} lines skipped: malformed, or past the limit of a family)", skipped) : std::string());
			}

			std::mutex mutex;
			std::mutex saveMutex;
			bool loaded = false;
			std::map<std::string, std::set<ProgramKey>> keys;
			std::set<std::string> full;  // the tags whose limit was logged
		};
	}

	struct EngineDrawPrograms::Impl
	{
		std::string family;
		std::string tag;
		ProgramSource source;
		// The failure of a build no draw needs yet. The build hands this back in place of a program, so the program service does not
		// end the session.
		struct BuildFailure
		{
			std::string why;
		};
		// A key's build on the program service: its slot, null when the key has no ORG form, and the failure its build may return,
		// null for a key a draw asked for.
		struct Build
		{
			std::shared_ptr<Service::Slot> slot;
			std::shared_ptr<BuildFailure> failure;

			/** @brief Whether the finished build failed. */
			bool Failed() const { return failure && slot->program == failure; }
		};
		// Posted on the render thread.
		mutable std::mutex mutex;
		std::map<ProgramKey, Build> entries;
		// Rebuilds with the defines as they are now (RebuildAll). The entry draws until its rebuild is done, then the rebuild takes its
		// place. A failed rebuild leaves the entry drawing its previous program.
		std::map<ProgramKey, Build> rebuilds;
		std::atomic<bool> stale{ false };  // RebuildAll asked for rebuilds, posted on the render thread at the next Get or Epoch
		std::atomic<bool> rebuilding{ false };  // rebuilds is not empty
		std::atomic<std::uint64_t> epoch{ 0 };  // see EngineDrawPrograms::Epoch
		std::atomic<std::uint64_t> stillBuilding{ 0 };  // draws that found their program still building
		// Each stage request is compiled or queued once.
		std::mutex stageMutex;
		std::set<StageRequest> stages;

		Impl(std::string a_family, ProgramSource a_source) :
			family(std::move(a_family)), tag(TagOf(family)), source(std::move(a_source)) {}

		/** @brief The family's shader type. Its descriptors' defines follow from the type, so no engine shader object is needed. */
		RE::BSShader::Type ShaderType() const { return static_cast<RE::BSShader::Type>(source.shaderType); }

		/** @brief The defines a descriptor gives both stages, without VSHADER and PSHADER, plus the variant's. */
		Defines DefinesOf(std::uint32_t a_descriptor, DefineStage a_stage, std::uint32_t a_variant) const
		{
			Defines defines;
			const auto stage = a_stage == DefineStage::Vertex ? SIE::ShaderClass::Vertex : SIE::ShaderClass::Pixel;
			for (const auto& [name, value] : SIE::ShaderCache::GetCompileDefines(ShaderType(), stage, a_descriptor)) {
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

		/** @brief The desc both stages compile from, without targets or states. */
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

		/** @brief The program's desc from its key alone. Nothing, with a_why set, when it has no ORG form. Render thread. */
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

		/** @brief The key's name in the logs. */
		std::string LabelOf(const ProgramKey& a_key) const
		{
			return std::format("{}: descriptor {:#x} variant {} key {:08x}", family, a_key.descriptor, a_key.variant, HashOf(a_key));
		}

		/**
		 * @brief Render thread. Posts the key's build on the program service. Null, with a_why set, when the key has no ORG form.
		 * It gates no revision, since draws find it by key. A failed build is fatal at the next revision start (Programs::Collect).
		 * The manifest lists the key once its program is built, so a key that ends the session is not built again at the next start.
		 */
		std::shared_ptr<Service::Slot> Queue(const ProgramKey& a_key, std::string& a_why) const
		{
			auto desc = DescOf(a_key, a_why);
			if (!desc)
				return nullptr;
			return Service::Queue(LabelOf(a_key), [desc = std::move(*desc), key = a_key, tag = tag]() -> std::shared_ptr<const void> {
				auto program = ProgramsDetail::Load(desc);
				if (program && Manifest::Get().Add(tag, key))
					ProgramsDetail::Post([] { Manifest::Get().Save(); });
				return program;
			}, false);
		}

		/**
		 * @brief Render thread. Posts the key's build as Queue does, except that a failed build hands back its BuildFailure in place of a
		 * program, so the session goes on. For a key no draw needs a new program of yet: a rebuild, or a key only the manifest lists.
		 * a_onFailure runs on the build's thread.
		 */
		Build QueueOptional(const ProgramKey& a_key, std::string& a_why, std::function<void(const std::string&)> a_onFailure = {}) const
		{
			auto desc = DescOf(a_key, a_why);
			if (!desc)
				return {};
			auto failure = std::make_shared<BuildFailure>();
			auto slot = Service::Queue(LabelOf(a_key), [desc = std::move(*desc), failure, onFailure = std::move(a_onFailure)]() -> std::shared_ptr<const void> {
				try {
					if (auto program = ProgramsDetail::Load(desc))
						return program;
					failure->why = "its build returned nothing (the error logged above has the compiler's messages)";
				} catch (const std::exception& e) {
					failure->why = e.what();
				}
				if (onFailure)
					onFailure(failure->why);
				return failure;
			}, false);
			return { std::move(slot), std::move(failure) };
		}

		/**
		 * @brief Render thread. Posts a rebuild of every key seen so far, since the defines a key compiles with (DefinesOf) follow
		 * CS's shader define state, which a shader cache reload can change (Effects 11's EFFECTS11, the user's shader defines).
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
			{
				// The engine loads its shaders again after a reload, so their stages precompile again with the new defines.
				std::scoped_lock lock(stageMutex);
				stages.clear();
			}
			for (const auto& key : keys) {
				std::string why;
				auto rebuild = QueueOptional(key, why);
				std::scoped_lock lock(mutex);
				rebuilds.insert_or_assign(key, std::move(rebuild));
				rebuilding.store(true, std::memory_order_release);
			}
			epoch.fetch_add(1, std::memory_order_acq_rel);
			logger::info("[DCLF] {}: {} programs rebuild on the program service with the current shader defines; each draws with its previous "
						 "program until then",
				family, keys.size());
		}

		/** @brief Render thread. Posts the rebuilds RebuildAll asked for, if it did. */
		void PostRebuildsIfStale()
		{
			if (stale.exchange(false, std::memory_order_acq_rel) && ProgramsDetail::Available())
				PostRebuilds();
		}

		/**
		 * @brief Under mutex. Moves the rebuild into its entry once it is done. Null has no ORG form with the new defines either. A failed
		 * rebuild is dropped and the entry keeps drawing its previous program. The family's first failure is logged with its reason; the
		 * rest are counted (ReasonLog).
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
		/** @brief The families PrecompileStages serves, registered at install. */
		struct StageRegistry
		{
			std::mutex mutex;
			std::vector<EngineDrawPrograms::Impl*> families;
			bool started = false;  // the runtime had a compiler, so requests compile at once
			std::vector<std::tuple<EngineDrawPrograms::Impl*, const RE::BSShader*, StageRequest>> pending;
		};

		StageRegistry& Stages()
		{
			static StageRegistry registry;
			return registry;
		}

		/** @brief Compiles one stage request into the shader store. Blocks, so call on a compile thread. */
		void CompileStageRequest(EngineDrawPrograms::Impl& a_impl, const RE::BSShader&, const StageRequest& a_request)
		{
			try {
				auto desc = a_impl.StageDescOf(a_request.descriptor, a_request.stage, a_request.variant);
				ProgramsDetail::ResolveDefines(desc);
				if (!RasterProgram::CompileStages(desc)) {
					static Util::ReasonLog failures("[DCLF] engine draw programs: a stage precompile failed", spdlog::level::warn);
					failures.Report(std::format("{} descriptor {:#x} variant {}", a_impl.family, a_request.descriptor, a_request.variant));
				}
			} catch (const std::exception& e) {
				logger::warn("[DCLF] {}: the stage precompile of descriptor {:#x} threw: {}", a_impl.family, a_request.descriptor, e.what());
			}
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
		std::erase_if(registry.pending, [&](const auto& a_request) { return std::get<0>(a_request) == impl.get(); });
	}

	std::size_t EngineDrawPrograms::Built() const
	{
		std::scoped_lock lock(impl->mutex);
		return static_cast<std::size_t>(std::ranges::count_if(impl->entries, [](const auto& a_entry) {
			const auto& build = a_entry.second;
			return build.slot && build.slot->done.load(std::memory_order_acquire) && build.slot->program && !build.Failed();
		}));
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

	std::shared_ptr<const RasterProgram> EngineDrawPrograms::Get(const ProgramKey& a_key, const RE::BSShader&, bool* a_building)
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
				// Never waited for. The setup batch builds the manifest's keys, so only a key first seen after setup gets here.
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
		// Never seen, so posted to the program service. Never built here.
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
		// A test switch for a cold shader store's first run. The manifest is still read and saved, so it keeps its keys.
		static const bool prebuild = ::Switches::Value("CS_DCLF_PROGRAM_MANIFEST") != "0";
		if (!prebuild) {
			logger::info("[DCLF] {}: the manifest's programs are not queued (CS_DCLF_PROGRAM_MANIFEST=0); each builds at its first draw", impl->family);
			return;
		}
		const auto keys = Manifest::Get().Of(impl->tag);
		std::size_t queued = 0, refused = 0, dropped = 0;
		// A manifest written by an older build can list a descriptor the family no longer builds: neither stage asks for it now.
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
			// No draw needs it yet, so a failure drops it from the manifest. It ends the session only once a draw asks for it (Get).
			auto build = impl->QueueOptional(key, why, [key, tag = impl->tag, label = impl->LabelOf(key)](const std::string& a_failure) {
				if (Manifest::Get().Remove(tag, key))
					ProgramsDetail::Post([] { Manifest::Get().Save(); });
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

	void PrecompileStages(const RE::BSShader& a_shader, bool a_pixel, std::uint32_t a_descriptor)
	{
		auto& registry = Stages();
		std::vector<std::pair<EngineDrawPrograms::Impl*, StageRequest>> now;
		{
			std::scoped_lock lock(registry.mutex);
			for (auto* family : registry.families) {
				if (family->source.shaderType != static_cast<std::uint32_t>(a_shader.shaderType.underlying()) || !family->source.stagesOf)
					continue;
				std::vector<StageRequest> requests;
				family->source.stagesOf(a_pixel, a_descriptor, requests);
				for (const auto& request : requests) {
					{
						std::scoped_lock stageLock(family->stageMutex);
						if (!family->stages.insert(request).second)
							continue;
					}
					if (registry.started)
						now.emplace_back(family, request);
					else
						registry.pending.emplace_back(family, &a_shader, request);
				}
			}
		}
		// As CS's compile jobs, so neither the engine's shader load nor ShaderCompilationTask waits on a compile here.
		for (const auto& [family, request] : now)
			SIE::ShaderCache::Instance().RunCompileJob([family, shader = &a_shader, request] { CompileStageRequest(*family, *shader, request); });
	}

	void StartStagePrecompile()
	{
		auto& registry = Stages();
		std::vector<std::tuple<EngineDrawPrograms::Impl*, const RE::BSShader*, StageRequest>> pending;
		{
			std::scoped_lock lock(registry.mutex);
			if (registry.started || !RenderGraphRuntime::Get().ShaderCompiler())
				return;
			registry.started = true;
			pending.swap(registry.pending);
		}
		if (!pending.empty())
			logger::info("[DCLF] engine draw programs: {} stage builds kept from the engine's shader load start now", pending.size());
		for (const auto& request : pending)
			SIE::ShaderCache::Instance().RunCompileJob([request] {
				CompileStageRequest(*std::get<0>(request), *std::get<1>(request), std::get<2>(request));
			});
	}
}
