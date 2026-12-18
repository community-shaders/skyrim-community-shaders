// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/PublishedResources.h"

#include "EnginePorts/Engine.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/HostHooks.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/UndeclaredAccess.h"

#include <ORGModuleServices/Host/PublishedGraphResources.h>

#include <Resources/Buffers/VersionedBuffer.h>
#include <Resources/GloballyIndexedResource.h>
#include <Resources/VersionedTexture.h>

#include <ankerl/unordered_dense.h>

#include <optional>
#include <string>
#include <vector>

// The entries, their snapshots, the extension and the lookups are OMS's PublishedGraphResources. CS adds the twin and import
// overloads, and which entry exports a D3D11 view.
namespace PublishedResources
{
	namespace
	{
		org::services::host::PublishedGraphResources& Core()
		{
			static org::services::host::PublishedGraphResources s_core([] {
				org::services::host::PublishedGraphResources::Desc desc;
				desc.hooks = RenderGraph::MakeHostHooks();
				desc.extensionId = "cs.org.published-resources";
				desc.onIndexRead = [](std::string_view a_id, const std::source_location& a_where) {
					if (RenderGraph::UndeclaredAccess::On())
						RenderGraph::UndeclaredAccess::NotePublished(a_id, a_where);
				};
				// With the graph off the first user owns the entries, and another is logged once.
				desc.ownerChecked = [] { return RenderGraph::Engine::GraphMode(); };
				return desc;
			}());
			return s_core;
		}

		/** @brief What CS keeps beside a published entry: the D3D11 view readers find bound, and the twin whose export it is. */
		struct ExportEntry
		{
			std::string id;
			const ID3D11ShaderResourceView* srv = nullptr;  // compared, never used
			const GraphResources::Resource* twin = nullptr;  // its export is read through it while alive has not expired
			std::weak_ptr<const void> alive;
			const org::VersionedTexture* slot = nullptr;
			const org::VersionedBuffer* bufferSlot = nullptr;
		};

		/** @brief A string map key that finds by string_view without a copy. */
		struct IdHash
		{
			using is_transparent = void;
			using is_avalanching = void;
			std::uint64_t operator()(std::string_view a_id) const noexcept { return ankerl::unordered_dense::hash<std::string_view>{}(a_id); }
		};

		struct State
		{
			// In the core's entry order. Entries are only appended.
			std::vector<ExportEntry> entries;
			ankerl::unordered_dense::map<std::string, std::uint32_t, IdHash, std::equal_to<>> entryIndex;
			// Which entry exports a view, for ExportedId and IsExport: they are asked per draw and per texture slot. A versioned
			// twin's export changes only when a version is adopted, at a frame's Begin, so the answers hold for one frame and one
			// core Serial. One walk over the entries answers every view: a view missing from the map exports nothing. Render owner.
			struct ExportAnswer
			{
				std::uint32_t first = UINT32_MAX;  // the first entry whose export it is
				std::uint32_t named = UINT32_MAX;  // the first such entry with an id
			};
			ankerl::unordered_dense::map<const ID3D11ShaderResourceView*, ExportAnswer> exportAnswers;
			std::uint64_t exportAnswersFrame = ~0ull;
			std::uint64_t exportAnswersSerial = ~0ull;
		};

		State& Published()
		{
			static State s_state;
			return s_state;
		}

		ExportEntry* FindExport(std::string_view a_id)
		{
			Core().CheckOwner();
			auto& state = Published();
			const auto found = state.entryIndex.find(a_id);
			return found != state.entryIndex.end() ? &state.entries[found->second] : nullptr;
		}

		/** @brief The D3D11 export of an entry's twin. A versioned twin's export changes with each adopted version. */
		const ID3D11ShaderResourceView* ExportOf(const ExportEntry& a_entry)
		{
			if (a_entry.slot && a_entry.twin && !a_entry.alive.expired() && a_entry.twin->Versioned().get() == a_entry.slot)
				return a_entry.twin->SRV();
			if (a_entry.bufferSlot && a_entry.twin && !a_entry.alive.expired() && a_entry.twin->BufferVersions().get() == a_entry.bufferSlot)
				return a_entry.twin->SRV();
			return a_entry.srv;
		}

		/** @brief A cube gets TextureCube, a 2D array its full array, else Texture2D. */
		std::optional<org::SRVViewType> WholeView(const D3D11_TEXTURE2D_DESC& a_desc)
		{
			if (a_desc.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE)
				return a_desc.ArraySize > 6 ? std::nullopt : std::optional(org::SRVViewType::TextureCube);
			return a_desc.ArraySize > 1 ? std::optional(org::SRVViewType::Texture2DArrayFull) : std::optional(org::SRVViewType::Texture2D);
		}

		/** @brief What an entry is published from, either a twin, whose new versions it follows, or an import. */
		struct Source
		{
			std::string_view name;
			std::shared_ptr<org::Resource> resource;
			const ID3D11ShaderResourceView* srv = nullptr;
			const GraphResources::Resource* twin = nullptr;
			std::weak_ptr<const void> alive;
			std::shared_ptr<org::VersionedTexture> slot;  // a new version of it is not a new resource
			std::shared_ptr<org::VersionedBuffer> bufferSlot;
		};

		bool PublishEntry(std::string_view a_id, const Source& a_source, std::optional<org::SRVViewType> a_view)
		{
			auto& core = Core();
			// Fatal for another resource under a published id, or a new id after the first build.
			if (!core.Publish(a_id, { .name = a_source.name, .resource = a_source.resource, .slot = a_source.slot, .bufferSlot = a_source.bufferSlot, .alive = a_source.alive },
					a_view))
				return false;
			auto& state = Published();
			auto* entry = FindExport(a_id);
			if (!entry) {
				entry = &state.entries.emplace_back(ExportEntry{ .id = std::string(a_id), .slot = a_source.slot.get(), .bufferSlot = a_source.bufferSlot.get() });
				state.entryIndex.try_emplace(entry->id, static_cast<std::uint32_t>(state.entries.size() - 1));
			} else if (entry->srv != a_source.srv || entry->twin != a_source.twin) {
				core.NoteHostChange();
			}
			entry->srv = a_source.srv;
			entry->twin = a_source.twin;
			entry->alive = a_source.alive;
			return true;
		}

		void PublishAs(std::string_view a_id, const GraphResources::Resource& a_resource, std::optional<org::SRVViewType> a_view)
		{
			if (!RenderGraphRuntime::Get().Host() || !RenderGraphRuntime::Get().IsActive())
				RenderGraph::Fatal("published resources", fmt::format("{} not published as '{}': the render graph is not active", a_resource.Name(), a_id));
			if (!a_resource || a_id.empty())
				RenderGraph::Fatal("published resources", fmt::format("{} not published as '{}': it has no graph resource or no id", a_resource.Name(), a_id));
			if (a_resource.Aliasable())
				RenderGraph::Fatal("published resources", fmt::format("{} not published as '{}': the graph may alias it (a transient, not exported), so another epoch would read nothing",
					a_resource.Name(), a_id));
			PublishEntry(a_id,
				{ .name = a_resource.Name(), .resource = a_resource.Graph(), .srv = a_resource.SRV(), .twin = &a_resource, .alive = a_resource.Alive(), .slot = a_resource.Versioned(),
					.bufferSlot = a_resource.BufferVersions() },
				a_view);
		}

		/** @brief The whole-resource view matching a 2D SRV's own dimension. None for another dimension. */
		std::optional<org::SRVViewType> WholeViewOf(const ID3D11ShaderResourceView* a_srv)
		{
			if (!a_srv)
				return std::nullopt;
			D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
			const_cast<ID3D11ShaderResourceView*>(a_srv)->GetDesc(&desc);
			switch (desc.ViewDimension) {
			case D3D11_SRV_DIMENSION_TEXTURE2D:
				return org::SRVViewType::Texture2D;
			case D3D11_SRV_DIMENSION_TEXTURE2DARRAY:
				return org::SRVViewType::Texture2DArrayFull;
			case D3D11_SRV_DIMENSION_TEXTURECUBE:
				return org::SRVViewType::TextureCube;
			default:
				return std::nullopt;
			}
		}
	}

	void Publish(std::string_view a_id, const GraphResources::Resource& a_resource)
	{
		PublishAs(a_id, a_resource, std::nullopt);
	}

	void Publish(std::string_view a_id, const GraphResources::Texture2D& a_texture)
	{
		PublishAs(a_id, a_texture, WholeView(a_texture.Desc()));
	}

	void Publish(const GraphResources::Resource& a_resource)
	{
		Publish(a_resource.Name(), a_resource);
	}

	void Publish(const GraphResources::Texture2D& a_texture)
	{
		Publish(a_texture.Name(), a_texture);
	}

	bool PublishImport(std::string_view a_id, const FrameAnchors::Texture& a_import, const ID3D11ShaderResourceView* a_srv)
	{
		if (!RenderGraphRuntime::Get().Host() || !RenderGraphRuntime::Get().IsActive() || !a_import || a_id.empty()) {
			logger::warn("[ORG] import '{}' not published: {}", a_id, a_import ? "the render graph is not active" : "it has no graph resource");
			return false;
		}
		const auto view = WholeViewOf(a_srv);
		if (!view) {
			logger::error("[ORG] import '{}' not published: its view is not a 2D texture, a 2D array or a cube", a_id);
			return false;
		}
		// A slot is the id's resolver in every graph, and ShaderResourceIndex follows its current version.
		std::shared_ptr<org::Resource> resource = a_import.Slot() ? a_import.Slot()->CurrentResource() : a_import.Plain();
		return PublishEntry(a_id, { .name = a_id, .resource = std::move(resource), .srv = a_srv, .slot = a_import.Slot() }, view);
	}

	bool IsPublished(std::string_view a_id)
	{
		return Core().IsPublished(a_id);
	}

	bool IsRegistered(std::string_view a_id)
	{
		return Core().IsRegistered(a_id);
	}

	bool IsExportOf(const ID3D11ShaderResourceView* a_view, std::string_view a_id)
	{
		if (!a_view)
			return false;
		const auto* entry = FindExport(a_id);
		return entry && ExportOf(*entry) == a_view;
	}

	bool ShaderResourceIndex(std::string_view a_id, std::uint32_t& a_index, std::source_location a_where)
	{
		return Core().ShaderResourceIndex(a_id, a_index, a_where);
	}

	bool StencilResourceIndex(std::string_view a_id, std::uint32_t& a_index, std::source_location a_where)
	{
		return Core().StencilResourceIndex(a_id, a_index, a_where);
	}

	bool IsVersioned(std::string_view a_id)
	{
		return Core().IsVersioned(a_id);
	}

	std::uint32_t ShaderResourceVariant(std::string_view a_id)
	{
		return Core().ShaderResourceVariant(a_id);
	}

	std::uint64_t ResourceIdOf(std::string_view a_id)
	{
		return Core().ResourceIdOf(a_id);
	}

	namespace
	{
		/** @brief Fills State::exportAnswers with every entry's export, in one walk over the entries. */
		void BuildExportAnswers(State& a_state)
		{
			a_state.exportAnswers.clear();
			for (std::uint32_t i = 0; i < a_state.entries.size(); ++i) {
				const auto* view = ExportOf(a_state.entries[i]);
				if (!view)
					continue;
				auto& answer = a_state.exportAnswers[view];
				if (answer.first == UINT32_MAX)
					answer.first = i;
				if (answer.named == UINT32_MAX && !a_state.entries[i].id.empty())
					answer.named = i;
			}
		}

		/** @brief Which entries export a view (State::exportAnswers). A found answer is checked again before it is used. */
		State::ExportAnswer ExportAnswerOf(const ID3D11ShaderResourceView* a_view)
		{
			auto& core = Core();
			core.CheckOwner();
			auto& state = Published();
			const std::uint64_t frame = RenderGraph::Frame::Driver::Current().frame;
			const std::uint64_t serial = core.Serial();
			if (state.exportAnswersFrame != frame || state.exportAnswersSerial != serial) {
				BuildExportAnswers(state);
				state.exportAnswersFrame = frame;
				state.exportAnswersSerial = serial;
			}
			const auto found = state.exportAnswers.find(a_view);
			if (found == state.exportAnswers.end())
				return {};
			if (ExportOf(state.entries[found->second.first]) == a_view)
				return found->second;
			// An export changed inside the frame: walk again.
			BuildExportAnswers(state);
			const auto again = state.exportAnswers.find(a_view);
			return again != state.exportAnswers.end() ? again->second : State::ExportAnswer{};
		}
	}

	std::string ExportedId(const ID3D11ShaderResourceView* a_view)
	{
		if (!a_view)
			return {};
		const auto answer = ExportAnswerOf(a_view);
		return answer.first != UINT32_MAX ? Published().entries[answer.first].id : std::string{};
	}

	bool IsExport(const ID3D11ShaderResourceView* a_view)
	{
		if (!a_view)
			return false;
		return ExportAnswerOf(a_view).named != UINT32_MAX;
	}

	const org::IVersionedResource* VersionedSlotOf(std::string_view a_id)
	{
		return Core().VersionedSlotOf(a_id);
	}

	std::uint64_t Serial()
	{
		return Core().Serial();
	}
}
