
#include "RenderGraph/PublishedResources.h"

#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/HostHooks.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include <ORGModuleServices/Host/PublishedGraphResources.h>

#include <Resources/Buffers/VersionedBuffer.h>
#include <Resources/GloballyIndexedResource.h>
#include <Resources/VersionedTexture.h>

#include <ankerl/unordered_dense.h>

#include <optional>
#include <string>
#include <vector>

// OMS's PublishedGraphResources with CS's twin and import overloads, and which entry exports a D3D11 view.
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
				return desc;
			}());
			return s_core;
		}

		/** @brief What CS keeps beside a published entry. */
		struct ExportEntry
		{
			std::string id;
			const ID3D11ShaderResourceView* srv = nullptr;   // the view readers find bound; compared, never used
			const GraphResources::Resource* twin = nullptr;  // the resource whose export it is, valid while alive has not expired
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
			std::vector<ExportEntry> entries;  // in the core's entry order, only appended
			ankerl::unordered_dense::map<std::string, std::uint32_t, IdHash, std::equal_to<>> entryIndex;
			// Asked per draw and per texture slot. A twin's export changes only when a version is adopted, at a frame's Begin, so the answers
			// hold for one frame and one core Serial. Render owner.
			ankerl::unordered_dense::map<const ID3D11ShaderResourceView*, std::uint32_t> exportAnswers;  // the first entry whose export it is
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

		/** @brief A versioned twin's export changes with each adopted version. */
		const ID3D11ShaderResourceView* ExportOf(const ExportEntry& a_entry)
		{
			const bool current = a_entry.twin && !a_entry.alive.expired() &&
			                     ((a_entry.slot && a_entry.twin->Versioned().get() == a_entry.slot) ||
									 (a_entry.bufferSlot && a_entry.twin->BufferVersions().get() == a_entry.bufferSlot));
			return current ? a_entry.twin->SRV() : a_entry.srv;
		}

		/** @brief The whole-resource view. a_array: a 2D array view for a single slice too. */
		std::optional<org::SRVViewType> WholeView(const D3D11_TEXTURE2D_DESC& a_desc, bool a_array)
		{
			if (a_desc.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE)
				return a_desc.ArraySize > 6 ? std::nullopt : std::optional(org::SRVViewType::TextureCube);
			return a_array || a_desc.ArraySize > 1 ? std::optional(org::SRVViewType::Texture2DArrayFull) : std::optional(org::SRVViewType::Texture2D);
		}

		/** @brief A twin, whose new versions the entry follows, or an import. */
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
			// Fatal for another resource under a published id, or for a new id after the first build.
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
				{ .name = a_resource.Name(), .resource = a_resource.Graph(), .srv = a_resource.SRV(), .twin = &a_resource, .alive = a_resource.Alive(), .slot = a_resource.Versioned(), .bufferSlot = a_resource.BufferVersions() },
				a_view);
		}

		/** @brief The whole-resource view of a 2D SRV's own dimension. */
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
		PublishAs(a_id, a_texture, WholeView(a_texture.Desc(), a_texture.ArrayViews()));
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

	std::uint32_t ShaderResourceVariant(std::string_view a_id)
	{
		return Core().ShaderResourceVariant(a_id);
	}

	namespace
	{
		void BuildExportAnswers(State& a_state)
		{
			a_state.exportAnswers.clear();
			for (std::uint32_t i = 0; i < a_state.entries.size(); ++i)
				if (const auto* view = ExportOf(a_state.entries[i]))
					a_state.exportAnswers.try_emplace(view, i);
		}

		/** @brief The entry that exports a view, or null. */
		const ExportEntry* ExportedEntry(const ID3D11ShaderResourceView* a_view)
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
			const auto find = [&]() -> const ExportEntry* {
				const auto found = state.exportAnswers.find(a_view);
				return found != state.exportAnswers.end() ? &state.entries[found->second] : nullptr;
			};
			const auto* entry = find();
			if (!entry || ExportOf(*entry) == a_view)
				return entry;
			BuildExportAnswers(state);  // an export changed inside the frame
			return find();
		}
	}

	std::string ExportedId(const ID3D11ShaderResourceView* a_view)
	{
		const auto* entry = a_view ? ExportedEntry(a_view) : nullptr;
		return entry ? entry->id : std::string{};
	}

	bool IsExport(const ID3D11ShaderResourceView* a_view)
	{
		return a_view && ExportedEntry(a_view);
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
