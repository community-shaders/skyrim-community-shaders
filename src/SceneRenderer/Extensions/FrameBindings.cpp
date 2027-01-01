#include "SceneRenderer/Extensions/FrameBindings.h"
#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/ImageImport.h"
#include "RenderGraph/ImageRegistry.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/Relocation/Holders.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "SceneRenderer/Extensions/Materials.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Render/Internal.h"
#include "Utils/D3D.h"

#include <Render/PassBuilders.h>
#include <Resources/VersionedResource.h>

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <atomic>
#include <format>
#include <initializer_list>
#include <memory>
#include <vector>

namespace SceneRenderer::Extensions
{
	void FrameBindingValuesOf(const org::services::NamedVersions& a_sealed, const Draws::SceneBuffers& a_scene, std::uint32_t a_frame, FrameBindingValues& a_out,
		bool a_renderThread)
	{
		const auto bindings = RegisteredFrameBindings();
		for (std::size_t i = 0; i < bindings.size(); ++i) {
			Api::FrameBindingSelect select{ a_scene, a_frame, a_renderThread };
			select.adopted = &a_sealed;
			if (bindings[i].select)
				bindings[i].select(select);
			else if (a_renderThread)
				select.index = FrameValues::Get().RowSetIndex(bindings[i].rowSet);
			a_out[i] = select.buffer && *select.buffer     ? a_sealed.Of(**select.buffer).srvIndex :
			           a_renderThread && select.index != 0 ? select.index :
			                                                 kNoFrameBinding;
		}
	}

	void WriteFrameBindings(const FrameBindingValues& a_values, std::span<std::uint32_t> a_textures)
	{
		const auto bindings = RegisteredFrameBindings();
		for (std::size_t i = 0; i < bindings.size(); ++i)
			if (a_values[i] != kNoFrameBinding && bindings[i].textureRegister < a_textures.size())
				a_textures[bindings[i].textureRegister] = a_values[i];
	}

	bool FrameBindingRegister(std::uint32_t a_register)
	{
		for (const auto& binding : RegisteredFrameBindings())
			if (binding.textureRegister == a_register)
				return true;
		return false;
	}

	bool FrameTextureRegister(std::uint32_t a_register)
	{
		return a_register == kCharacterLightRegister || (!CoreFrameRegister(a_register) && FeatureTextureSlotOf(a_register) < 0 && !FrameBindingRegister(a_register));
	}

	bool DepthFrameTextureRegister(std::uint32_t a_register)
	{
		return a_register == kCharacterLightRegister || (FrameTextureRegister(a_register) && VertexFrameTexture(a_register));
	}

	namespace
	{
		// Every frame texture's graph ids once each. With a_faces, a texture's own faces ids if it has them (per-epoch views), else
		// its graph ids if the faces read it.
		std::vector<std::string_view> GraphIdsOf(bool a_faces)
		{
			std::vector<std::string_view> ids;
			const auto add = [&](const auto& a_ids) {
				for (const auto id : a_ids)
					if (!id.empty() && std::ranges::find(ids, id) == ids.end())
						ids.push_back(id);
			};
			for (const auto& texture : RegisteredFrameTextures())
				if (a_faces && texture.FacesOwnIds())
					add(texture.facesGraphResources);
				else if (!a_faces || texture.faces)
					add(texture.graphResources);
			return ids;
		}

		// Replaced whole, and it only ever grows.
		struct DeclaredIds
		{
			std::vector<std::string_view> ids;
			ankerl::unordered_dense::set<std::string_view> set;
			bool Has(std::string_view a_id) const { return set.contains(a_id); }
		};
		std::atomic<std::shared_ptr<const DeclaredIds>> s_declared;
		std::atomic<std::uint64_t> s_declaredGeneration{ 0 };

		// Kept per thread while no build adds an id, because the atomic load locks and commits ask per register.
		const std::shared_ptr<const DeclaredIds>& DeclaredNow()
		{
			thread_local std::uint64_t t_generation = ~0ull;
			thread_local std::shared_ptr<const DeclaredIds> t_declared;
			const std::uint64_t generation = s_declaredGeneration.load(std::memory_order_acquire);
			if (generation != t_generation) {
				t_declared = s_declared.load(std::memory_order_acquire);
				t_generation = generation;
			}
			return t_declared;
		}

		// The published lookups, kept while their answers hold, because the faces, colour and grass commits ask the same ones every
		// frame. A publish, a relocation, a newly declared id or the runtime stopping drops them all. A versioned id's answer holds
		// only while its adopted version is current. Render thread only.
		class GraphAnswers
		{
		public:
			// An empty read means none of the ids is read.
			struct Answer
			{
				std::string_view read;
				std::uint32_t index = 0;
			};

			// Only if a build declared a_id and it is published. a_id must be a static string.
			std::optional<std::uint32_t> DeclaredIndex(std::string_view a_id, const DeclaredIds* a_declared)
			{
				Refresh();
				if (const auto found = indices.find(a_id); found != indices.end() && Holds(found->second))
					return found->second.answer.read.empty() ? std::nullopt : std::optional(found->second.answer.index);
				Kept kept;
				if (a_declared && a_declared->Has(a_id)) {
					kept.Follow(PublishedResources::VersionedSlotOf(a_id));
					if (PublishedResources::ShaderResourceIndex(a_id, kept.answer.index))
						kept.answer.read = a_id;
				}
				indices.insert_or_assign(a_id, kept);
				return kept.answer.read.empty() ? std::nullopt : std::optional(kept.answer.index);
			}

			// For a reader that declares a_id itself. The answer keeps its own copy of the id.
			std::optional<std::uint32_t> PublishedIndex(std::string_view a_id)
			{
				Refresh();
				if (const auto found = published.find(a_id); found != published.end() && Holds(found->second))
					return found->second.answer.read.empty() ? std::nullopt : std::optional(found->second.answer.index);
				Kept kept;
				kept.Follow(PublishedResources::VersionedSlotOf(a_id));
				if (PublishedResources::ShaderResourceIndex(a_id, kept.answer.index))
					kept.answer.read = a_id;
				published.insert_or_assign(std::string(a_id), kept);
				return kept.answer.read.empty() ? std::nullopt : std::optional(kept.answer.index);
			}

			// The first declared id whose export a_view is. a_ids must be static.
			Answer ExportIndex(const ID3D11ShaderResourceView* a_view, std::span<const std::string_view> a_ids, const DeclaredIds* a_declared)
			{
				Refresh();
				const ExportKey key{ a_view, a_ids.data(), a_ids.size() };
				if (const auto found = exports.find(key); found != exports.end() && Holds(found->second))
					return found->second.answer;
				Kept kept;
				for (const auto id : a_ids) {
					if (id.empty() || !a_declared || !a_declared->Has(id))
						continue;
					kept.Follow(PublishedResources::VersionedSlotOf(id));
					if (PublishedResources::IsExportOf(a_view, id) && PublishedResources::ShaderResourceIndex(id, kept.answer.index)) {
						kept.answer.read = id;
						break;
					}
				}
				exports.insert_or_assign(key, kept);
				return kept.answer;
			}

		private:
			// An answer and the versioned slots it read, with the version each had.
			struct Kept
			{
				static constexpr std::size_t kSlots = 16;
				Answer answer;
				std::array<const org::IVersionedResource*, kSlots> slots{};
				std::array<std::uint64_t, kSlots> numbers{};
				std::uint32_t followed = 0;
				bool unkept = false;  // read more slots than it can follow, so it is asked again every time

				void Follow(const org::IVersionedResource* a_slot)
				{
					if (!a_slot)
						return;
					if (followed == kSlots) {
						unkept = true;
						return;
					}
					slots[followed] = a_slot;
					numbers[followed++] = a_slot->CurrentNumber();
				}
			};
			struct ExportKey
			{
				const ID3D11ShaderResourceView* view;
				const std::string_view* ids;
				std::size_t count;
				bool operator==(const ExportKey&) const = default;
			};
			struct ExportKeyHash
			{
				using is_avalanching = void;
				std::uint64_t operator()(const ExportKey& a_key) const noexcept
				{
					const auto mix = [](std::uint64_t a_hash, std::uint64_t a_value) { return ankerl::unordered_dense::detail::wyhash::mix(a_hash ^ a_value, 0x9E3779B97F4A7C15ull); };
					return mix(mix(reinterpret_cast<std::uintptr_t>(a_key.view), reinterpret_cast<std::uintptr_t>(a_key.ids)), a_key.count);
				}
			};

			static bool Holds(const Kept& a_kept)
			{
				if (a_kept.unkept)
					return false;
				for (std::uint32_t i = 0; i < a_kept.followed; ++i)
					if (a_kept.slots[i]->CurrentNumber() != a_kept.numbers[i])
						return false;
				return true;
			}

			void Refresh()
			{
				const std::array<std::uint64_t, 4> now{ PublishedResources::Serial(), RenderGraph::Relocation::InPlaceHead(),
					s_declaredGeneration.load(std::memory_order_acquire), RenderGraphRuntime::Get().IsActive() ? 1ull : 0ull };
				if (now == holdsFor)
					return;
				holdsFor = now;
				indices.clear();
				published.clear();
				exports.clear();
			}

			std::array<std::uint64_t, 4> holdsFor{ ~0ull, ~0ull, ~0ull, ~0ull };
			ankerl::unordered_dense::map<std::string_view, Kept> indices;
			struct IdHash
			{
				using is_transparent = void;
				using is_avalanching = void;
				std::uint64_t operator()(std::string_view a_id) const noexcept { return ankerl::unordered_dense::hash<std::string_view>{}(a_id); }
			};
			ankerl::unordered_dense::map<std::string, Kept, IdHash, std::equal_to<>> published;
			ankerl::unordered_dense::map<ExportKey, Kept, ExportKeyHash> exports;
		};

		GraphAnswers& Answers()
		{
			static GraphAnswers s_answers;
			return s_answers;
		}
	}

	std::span<const std::string_view> ColourGraphTextureIds()
	{
		static const auto s_ids = GraphIdsOf(false);
		return s_ids;
	}

	bool VertexFrameTexture(std::uint32_t a_register)
	{
		return std::ranges::any_of(RegisteredFrameTextures(), [&](const auto& a_texture) { return a_texture.depth && a_texture.textureRegister == a_register; });
	}

	std::span<const std::string_view> DepthGraphTextureIds()
	{
		static const auto s_ids = [] {
			std::vector<std::string_view> ids;
			for (const auto& texture : RegisteredFrameTextures())
				for (const auto id : texture.graphResources)
					if (texture.depth && !id.empty() && std::ranges::find(ids, id) == ids.end())
						ids.push_back(id);
			return ids;
		}();
		return s_ids;
	}

	std::span<const std::string_view> FacesGraphTextureIds()
	{
		static const auto s_ids = GraphIdsOf(true);
		return s_ids;
	}

	void DeclarePublishedRead(org::RenderPassBuilder& a_builder, std::string_view a_id)
	{
		const org::SrvView view{ .variant = PublishedResources::ShaderResourceVariant(a_id) };
		(void)a_builder.ShaderResource(org::ResourceIdentifier(a_id), view);
	}

	void DeclareGraphTextures(org::RenderPassBuilder& a_builder, std::span<const std::string_view> a_ids)
	{
		const auto& declared = DeclaredNow();
		std::vector<std::string_view> added;
		for (const auto id : a_ids) {
			// A feature that is not loaded publishes none, and declaring an id no graph registers fails the build.
			if (!PublishedResources::IsRegistered(id))
				continue;
			DeclarePublishedRead(a_builder, id);
			if (!declared || !declared->Has(id))
				added.push_back(id);
		}
		if (added.empty())
			return;
		auto next = std::make_shared<DeclaredIds>();
		if (declared)
			*next = *declared;
		for (const auto id : added)
			if (next->set.insert(id).second)
				next->ids.push_back(id);
		s_declared.store(std::move(next), std::memory_order_release);
		s_declaredGeneration.fetch_add(1, std::memory_order_acq_rel);
	}

	bool DeclaredTextureIndex(std::span<const std::string_view> a_ids, std::uint32_t& a_index)
	{
		// Only an id a graph build declared, so the graph orders the read after its writes.
		const auto& declared = DeclaredNow();
		for (const auto id : a_ids) {
			if (id.empty())
				continue;
			if (const auto index = Answers().DeclaredIndex(id, declared.get())) {
				a_index = *index;
				return true;
			}
		}
		return false;
	}

	bool GraphTextureIndex(const ID3D11ShaderResourceView* a_view, std::span<const std::string_view> a_ids, std::uint32_t& a_index)
	{
		if (!a_view)
			return false;
		const auto answer = Answers().ExportIndex(a_view, a_ids, DeclaredNow().get());
		if (answer.read.empty())
			return false;
		a_index = answer.index;
		return true;
	}

	bool PublishedIndex(std::string_view a_id, std::uint32_t& a_index)
	{
		const auto index = Answers().PublishedIndex(a_id);
		if (index)
			a_index = *index;
		return index.has_value();
	}

	namespace
	{
		std::string_view GraphIdOf(const Api::FrameTexture& a_texture)
		{
			if (a_texture.graphId)
				return a_texture.graphId();
			std::uint32_t index = 0;
			const auto id = a_texture.graphResources.front();
			return !id.empty() && PublishedIndex(id, index) ? id : std::string_view{};
		}
	}

	std::string_view MainGraphIdOf(const Api::FrameTexture& a_texture)
	{
		const auto id = GraphIdOf(a_texture);
		return id.empty() && a_texture.standingGraphId ? a_texture.standingGraphId() : id;
	}

	bool FrameTextureIndex(const Api::FrameTexture& a_texture, std::uint32_t& a_index, bool a_faces)
	{
		// Only an id the registration lists: that string is static, so the answers may keep it.
		const std::string_view asked = a_faces ? GraphIdOf(a_texture) : MainGraphIdOf(a_texture);
		const auto listed = asked.empty() ? a_texture.graphResources.end() : std::ranges::find(a_texture.graphResources, asked);
		return listed != a_texture.graphResources.end() && DeclaredTextureIndex(std::span(&*listed, 1), a_index);
	}

	namespace
	{
		std::vector<std::string_view> EngineTargetIds(std::initializer_list<RE::RENDER_TARGET> a_targets)
		{
			static std::vector<std::unique_ptr<std::string>> s_names;  // the returned views point into them
			std::vector<std::string_view> ids;
			for (const auto target : a_targets) {
				s_names.push_back(std::make_unique<std::string>(std::format("Engine::{}", magic_enum::enum_name(target))));
				ids.emplace_back(*s_names.back());
			}
			return ids;
		}
	}

	std::span<const std::string_view> CharacterLightGraphTextureIds()
	{
		return RenderGraph::Engine::ImageSpace::AdaptedLuminanceIds();
	}

	bool AdaptedLuminanceTextureIndex(std::uint32_t& a_index)
	{
		// The passes that read it run before the HDR effect writes the pair's other one, so the frame's first answer holds for the
		// rest of it, even after the effect was staged. Render thread only.
		static struct
		{
			std::uint64_t frame = ~0ull;
			std::string_view id;
		} s_adapted;
		const auto frame = RenderGraph::Frame::Driver::Current().frame;
		if (s_adapted.frame != frame)
			s_adapted = { frame, RenderGraph::Engine::ImageSpace::AdaptedLuminanceId() };
		const auto id = s_adapted.id;
		if (id.empty())
			return false;
		// Only a declared read, so the graph orders it against the post stage's write.
		const auto index = Answers().DeclaredIndex(id, DeclaredNow().get());
		if (!index)
			return false;
		a_index = *index;
		return true;
	}

	std::span<const std::string_view> ShadowMaskGraphTextureIds()
	{
		static const auto s_ids = EngineTargetIds({ RE::RENDER_TARGET::kSHADOW_MASK });
		return s_ids;
	}

	bool EngineTargetTextureIndex(ID3D11ShaderResourceView* a_view, std::span<const std::string_view> a_ids, std::uint32_t& a_index)
	{
		if (!a_view)
			return false;
		// The export is the D3D11 view a handle wraps. A native handle wraps none, so it is the export itself.
		auto* view = RenderGraph::Engine::Tripwire::Unwrap(a_view);
		if (!view)
			view = a_view;
		return GraphTextureIndex(view, a_ids, a_index);
	}

	bool FrameRegisterProvided(std::uint32_t a_register)
	{
		return a_register == kCharacterLightRegister || FrameTextureIndices()[a_register] != kNoFrameTexture ||
		       std::ranges::any_of(RegisteredFrameData(), [&](const auto& a_data) { return a_data.textureRegister == a_register; });
	}

	void UnprovidedFrameRegister(std::string_view a_reader, std::uint32_t a_register)
	{
		::RenderGraph::Fatal("DCLF frame textures", fmt::format("{} reads t{}, which no feature registers (Api/FrameBindings.h)", a_reader, a_register));
	}
}
