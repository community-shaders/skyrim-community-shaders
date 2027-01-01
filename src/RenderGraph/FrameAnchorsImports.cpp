// Engine textures imported into the graph. A new texture of the same shape under an id becomes the next version of the id's slot.

#include "RenderGraph/FrameAnchorsInternal.h"

#include "EnginePorts/Targets/EngineTargetSet.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "Globals.h"
#include "RenderGraph/BuildManager.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/BoundaryCheck.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ImageImport.h"
#include "RenderGraph/ImageRegistry.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/PublishedResources.h"
#include "Snapshot/EngineReads.h"
#include "Utils/Logging.h"

#include <DirectXTex.h>
#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/PreparedPass.h>

#include <Resources/ExternalTextureResource.h>
#include <Resources/PixelBuffer.h>
#include <rhi_helpers.h>

#include <algorithm>
#include <source_location>

namespace FrameAnchors
{
	using namespace detail;

	namespace
	{
		/** @brief Any view may be null. */
		org::TextureDescription DescribeColour(const D3D11_TEXTURE2D_DESC& a_desc, ID3D11ShaderResourceView* a_srv, ID3D11RenderTargetView* a_rtv,
			ID3D11UnorderedAccessView* a_uav)
		{
			org::TextureDescription desc{};
			desc.contentLifetime = rhi::ContentLifetime::Persistent;
			desc.format = rhi::helpers::ToRHI(a_desc.Format);
			desc.channels = 4;
			if (a_srv) {
				D3D11_SHADER_RESOURCE_VIEW_DESC view{};
				a_srv->GetDesc(&view);
				desc.hasSRV = true;
				desc.srvFormat = rhi::helpers::ToRHI(view.Format);
				desc.format = desc.srvFormat;
			}
			if (a_rtv) {
				D3D11_RENDER_TARGET_VIEW_DESC view{};
				a_rtv->GetDesc(&view);
				desc.hasRTV = true;
				desc.rtvFormat = rhi::helpers::ToRHI(view.Format);
			}
			if (a_uav) {
				D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
				a_uav->GetDesc(&view);
				desc.hasUAV = true;
				desc.uavFormat = rhi::helpers::ToRHI(view.Format);
				// For AnchorPasses::Clear.
				desc.hasNonShaderVisibleUAV = true;
			}
			return desc;
		}

		/** @brief a_read of a version's backing, whether imported or made by ORG. Zero or Unknown for anything else. */
		template <class Read>
		auto ReadBacking(const org::Resource* a_resource, Read a_read)
		{
			if (const auto* external = dynamic_cast<const org::ExternalTextureResource*>(a_resource))
				return a_read(*external);
			if (const auto* texture = dynamic_cast<const org::PixelBuffer*>(a_resource))
				return a_read(*texture);
			return decltype(a_read(std::declval<const org::PixelBuffer&>())){};
		}

		std::uint32_t WidthOf(const org::Resource* a_resource)
		{
			return ReadBacking(a_resource, [](const auto& a_texture) { return a_texture.GetWidth(); });
		}

		std::uint32_t HeightOf(const org::Resource* a_resource)
		{
			return ReadBacking(a_resource, [](const auto& a_texture) { return a_texture.GetHeight(); });
		}

		rhi::Format ViewFormat(rhi::Format a_view, const org::TextureDescription& a_desc)
		{
			return a_view != rhi::Format::Unknown ? a_view : a_desc.format;
		}

		/** @brief An unnamed format asks for any. */
		bool HasView(bool a_have, rhi::Format a_haveFormat, bool a_want, rhi::Format a_wantFormat)
		{
			return !a_want || (a_have && (a_wantFormat == rhi::Format::Unknown || a_haveFormat == a_wantFormat));
		}

		bool Covers(const org::TextureDescription& a_have, const org::TextureDescription& a_want)
		{
			return HasView(a_have.hasSRV, ViewFormat(a_have.srvFormat, a_have), a_want.hasSRV, a_want.srvFormat) &&
			       HasView(a_have.hasRTV, ViewFormat(a_have.rtvFormat, a_have), a_want.hasRTV, a_want.rtvFormat) &&
			       HasView(a_have.hasDSV, ViewFormat(a_have.dsvFormat, a_have), a_want.hasDSV, a_want.dsvFormat) &&
			       HasView(a_have.hasUAV, ViewFormat(a_have.uavFormat, a_have), a_want.hasUAV, a_want.uavFormat) &&
			       (!a_want.hasNonShaderVisibleUAV || a_have.hasNonShaderVisibleUAV) && (!a_want.isCubemap || a_have.isCubemap);
		}

		/** @brief a_have plus the views of a_want it lacks. A view both have in different formats keeps a_have's, and a_conflict names it. */
		org::TextureDescription MergeViews(const org::TextureDescription& a_have, const org::TextureDescription& a_want, std::string& a_conflict)
		{
			auto merged = a_have;
			const auto add = [&](bool& a_mergedHas, rhi::Format& a_mergedFormat, bool a_wantHas, rhi::Format a_wantFormat, const char* a_name) {
				if (!a_wantHas)
					return;
				if (!a_mergedHas) {
					a_mergedHas = true;
					a_mergedFormat = a_wantFormat;
				} else if (a_wantFormat != rhi::Format::Unknown && ViewFormat(a_mergedFormat, merged) != a_wantFormat) {
					a_conflict = fmt::format("{}{}{} (format {} asked, {} kept)", a_conflict, a_conflict.empty() ? "" : ", ", a_name, static_cast<int>(a_wantFormat),
						static_cast<int>(ViewFormat(a_mergedFormat, merged)));
				}
			};
			add(merged.hasSRV, merged.srvFormat, a_want.hasSRV, a_want.srvFormat, "SRV");
			add(merged.hasRTV, merged.rtvFormat, a_want.hasRTV, a_want.rtvFormat, "RTV");
			add(merged.hasDSV, merged.dsvFormat, a_want.hasDSV, a_want.dsvFormat, "DSV");
			add(merged.hasUAV, merged.uavFormat, a_want.hasUAV, a_want.uavFormat, "UAV");
			merged.hasNonShaderVisibleUAV = merged.hasNonShaderVisibleUAV || a_want.hasNonShaderVisibleUAV;
			merged.isCubemap = merged.isCubemap || a_want.isCubemap;
			if (merged.channels == 0)
				merged.channels = a_want.channels;
			return merged;
		}

		void DescribeSubresources(org::TextureDescription& a_desc, const NativeImageInfo& a_image)
		{
			a_desc.imageDimensions.clear();
			const std::uint32_t mips = (std::max)(a_image.mipLevels, 1u);
			for (std::uint32_t mip = 0; mip < mips; ++mip)
				a_desc.imageDimensions.push_back({ (std::max)(a_image.extent.width >> mip, 1u), (std::max)(a_image.extent.height >> mip, 1u), 0, 0 });
			const std::uint32_t layers = (std::max)(a_image.arrayLayers, 1u);
			a_desc.isCubemap = a_desc.isCubemap && layers % 6 == 0;
			const std::uint32_t slices = a_desc.isCubemap ? layers / 6 : layers;
			a_desc.isArray = slices > 1;
			a_desc.arraySize = slices;
		}

		/** @brief Only the first 16 of each kind: they repeat whenever a texture is made again. */
		bool LogImportLine(std::atomic<std::uint32_t>& a_count)
		{
			return a_count.fetch_add(1, std::memory_order_relaxed) < 16;
		}

		/** @brief The one place an image becomes a graph resource. Null on failure. a_imported is false when native's own texture is the backing. */
		std::shared_ptr<org::GloballyIndexedResource> MakeBacking(const NativeImageInfo& a_image,
			org::TextureDescription& a_desc, const std::string& a_id, bool& a_imported)
		{
			auto& runtime = RenderGraphRuntime::Get();
			const auto image = reinterpret_cast<std::uint64_t>(a_image.image);
			a_imported = false;
			std::shared_ptr<org::GloballyIndexedResource> owned;
			if (const auto entry = RenderGraph::ImageRegistry::Find(image); entry && entry->kind == RenderGraph::ImageRegistry::Kind::Owned)
				owned = std::dynamic_pointer_cast<org::GloballyIndexedResource>(entry->resource);
			if (const auto* texture = dynamic_cast<const org::PixelBuffer*>(owned.get())) {
				const auto& made = texture->GetDescription();
				if (!Covers(made, a_desc)) {
					std::string conflict;
					const auto merged = MergeViews(made, a_desc, conflict);
					static std::atomic<std::uint32_t> logged{ 0 };
					if (LogImportLine(logged))
						logger::warn("[ORG] frame anchors: {}: the graph-owned texture {}{}{}; it stays the image's one graph resource", a_id,
							Covers(made, merged) ? "has the views asked for in other formats" : "lacks a view asked for, which its bind flags do not allow",
							conflict.empty() ? "" : ": ", conflict);
				}
				a_desc = made;
				DescribeSubresources(a_desc, a_image);
				return owned;
			}
			DescribeSubresources(a_desc, a_image);
			auto resource = RenderGraph::ImportGraphTexture(org::host::Device(*runtime.Host()), a_image, a_desc, a_id.c_str());
			if (!resource)
				logger::warn("[ORG] frame anchors: {} could not be imported", a_id);
			a_imported = resource != nullptr;
			return resource;
		}

		/** @brief The graph resource ORG already made for this image, else null. Fatal when it lacks a requested view. */
		Texture MadeTexture(ID3D11Texture2D* a_texture, std::uint64_t a_image, const org::TextureDescription& a_desc, std::string_view a_by)
		{
			// Native makes an exempt texture's graph resource on its first lookup, so this comes before Find.
			if (a_texture && !a_desc.hasRTV && !a_desc.hasUAV && !a_desc.hasDSV)
				(void)RenderGraph::Engine::Native::ImmutableTextureOf(a_texture, DXGI_FORMAT_UNKNOWN);
			auto made = RenderGraph::ImageRegistry::Find(a_image);
			if (!made || made->kind != RenderGraph::ImageRegistry::Kind::Made)
				return {};
			if (made->slot && made->slot->CurrentResource() != made->resource)
				made->slot.reset();
			if (made->views && !Covers(*made->views, a_desc)) {
				// A second import would be a second live graph resource of the image.
				RenderGraph::Fatal("frame anchors", fmt::format("{} asks for a view '{}' ({}) lacks. An image has one graph resource, so '{}' must be made "
																"with every view its importers use.",
														a_by, made->name, made->owner, made->name));
			}
			static std::atomic<std::uint32_t> loggedFound{ 0 };
			if (LogImportLine(loggedFound))
				logger::info("[ORG] frame anchors: {} is the image of '{}', which ORG made; it is that graph resource{}", a_by, made->name,
					made->slot ? "'s slot" : "");
			if (made->slot)
				return Texture(made->name, std::move(made->slot));
			return Texture(std::move(made->resource));
		}

		enum class Joined : std::uint8_t
		{
			Version,   // the next version, same size. Nothing is rebuilt
			Resized,   // the next version. Passes that read the size at build are made again
			NewShape,  // new format, mip or slice count: a new slot, and graphs using the old one rebuild
			Refused,   // outside the adoption point
		};

		/** @brief An import may change its texture or views only while the frame's adoption point runs the declared clients' keys. Elsewhere
		*  it is a tap error. */
		bool RefusedOutsideAdoption(std::string_view a_id, std::string_view a_change, const std::source_location& a_caller)
		{
			if (RenderGraph::Frame::Boundary::InAdoptionPoint())
				return false;
			RenderGraph::Frame::Driver::NoteTapError(RenderGraph::Frame::Driver::TapError::OutsideAdoption, RenderGraph::Frame::SegmentId::Count,
				fmt::format("the import '{}' {} at {} ({}), outside the frame's adoption point. An import changes only when a frame revision starts: "
							"import it in a declared client's key, with the variable it follows as a dependency",
					a_id, a_change, RenderGraph::Frame::Driver::SiteOf(a_caller), a_caller.function_name()));
			return true;
		}

		bool SameShapeClass(const NativeImageInfo& a_left, const NativeImageInfo& a_right)
		{
			return a_left.format == a_right.format && (std::max)(a_left.mipLevels, 1u) == (std::max)(a_right.mipLevels, 1u) &&
			       (std::max)(a_left.arrayLayers, 1u) == (std::max)(a_right.arrayLayers, 1u);
		}

		/** @brief Makes a_next the pending next version of a_slot, if the shape class matches. a_owner keeps it alive. */
		Joined JoinSlot(const std::shared_ptr<org::VersionedTexture>& a_slot, std::shared_ptr<org::GloballyIndexedResource> a_next,
			const NativeImageInfo& a_from, const NativeImageInfo& a_to, std::shared_ptr<const void> a_owner, std::string_view a_id,
			std::string_view a_change, const std::source_location& a_caller)
		{
			if (RefusedOutsideAdoption(a_id, a_change, a_caller))
				return Joined::Refused;
			if (!SameShapeClass(a_from, a_to))
				return Joined::NewShape;
			const bool sameSize = a_from.extent.width == a_to.extent.width && a_from.extent.height == a_to.extent.height;
			RenderGraph::Frame::Revision::PublishTexture(a_slot, std::move(a_next), std::move(a_owner));
			return sameSize ? Joined::Version : Joined::Resized;
		}

		/** @brief The id import or held loose slot whose slot a_image has in ImageRegistry. */
		std::shared_ptr<EngineImport> FindImage(State& a_state, std::uint64_t a_image)
		{
			const auto entry = RenderGraph::ImageRegistry::Find(a_image);
			if (!entry || !entry->slot)
				return nullptr;
			for (const auto& [id, import] : a_state.imports)
				if (import->slot == entry->slot)
					return import;
			std::erase_if(a_state.loose, [](const std::weak_ptr<EngineImport>& a_loose) {
				const auto loose = a_loose.lock();
				return !loose || loose->looseSlot.expired();
			});
			for (const auto& weak : a_state.loose)
				if (auto loose = weak.lock(); loose && loose->looseSlot.lock() == entry->slot)
					return loose;
			return nullptr;
		}

		/** @brief Makes a_backing the import's current version, and lets FindImage find the import by its image. */
		void NoteBacking(EngineImport& a_import, const std::shared_ptr<org::GloballyIndexedResource>& a_backing, bool a_imported,
			const std::shared_ptr<org::VersionedTexture>& a_slot)
		{
			a_import.backing = a_backing;
			a_import.ownsBacking = a_imported;
			RenderGraph::ImageRegistry::SetSlot(a_backing.get(), a_slot);
		}

		/** @brief Before the image can go. The anchors' own import is retired; native's texture only loses the slot. */
		void LetGoOfBacking(EngineImport& a_import)
		{
			const auto backing = a_import.backing.lock();
			a_import.backing.reset();
			if (!backing)
				return;
			if (a_import.ownsBacking) {
				RenderGraph::ImageRegistry::Retire(backing.get());
				return;
			}
			// By the D3D11 texture, since a relocation may have changed its image.
			if (const auto entry = RenderGraph::ImageRegistry::Find(a_import.texture.get()); entry && entry->resource == backing && entry->slot == a_import.Slot())
				RenderGraph::ImageRegistry::SetSlot(backing.get(), nullptr);
		}

		bool NamedElsewhere(const State& a_state, const std::shared_ptr<EngineImport>& a_import, std::string_view a_except)
		{
			return std::ranges::any_of(a_state.imports, [&](const auto& a_entry) { return a_entry.first != a_except && a_entry.second == a_import; });
		}

		/**
		* @brief Keeps the D3D11 texture alive for a slot version over the anchors' own import, so a graph that still names the version never
		* names a released image. Native's graph-owned texture owns its image and needs none.
		*/
		std::shared_ptr<const void> HeldTexture(ID3D11Texture2D* a_texture, bool a_imported, std::shared_ptr<const void> a_also = {})
		{
			if (!a_imported)
				return a_also;
			auto held = std::make_shared<EngineImport>();
			held->texture.copy_from(a_texture);
			if (!a_also)
				return held;
			return std::make_shared<const std::pair<std::shared_ptr<const void>, std::shared_ptr<const void>>>(std::move(held), std::move(a_also));
		}

		/** @brief Makes a_import's slot serve a_want's views too, by importing the image again as a pending version. Inside the adoption
		*  point only. */
		void EnsureViews(const std::shared_ptr<EngineImport>& a_import, const org::TextureDescription& a_want, std::string_view a_by,
			const std::source_location& a_caller)
		{
			if (Covers(a_import->views, a_want))
				return;
			auto slot = a_import->Slot();
			if (!slot)
				return;
			std::string conflict;
			auto merged = MergeViews(a_import->views, a_want, conflict);
			if (!conflict.empty()) {
				static std::atomic<std::uint32_t> logged{ 0 };
				if (LogImportLine(logged))
					logger::warn("[ORG] frame anchors: {} asks for a view of {}'s image in another format: {}; it gets the slot's", a_by, a_import->id, conflict);
			}
			if (Covers(a_import->views, merged))
				return;
			const auto old = slot->CurrentResource();
			// It already has every view its bind flags allow.
			if (dynamic_cast<const org::PixelBuffer*>(old.get())) {
				static std::atomic<std::uint32_t> logged{ 0 };
				if (LogImportLine(logged))
					logger::warn("[ORG] frame anchors: {} asks {}'s graph-owned texture for a view its bind flags do not allow; it keeps its views", a_by, a_import->id);
				return;
			}
			if (RefusedOutsideAdoption(a_import->id, fmt::format("was asked by {} for views its slot lacks", a_by), a_caller))
				return;
			DescribeSubresources(merged, a_import->info);
			// One live graph resource per image, so the current one goes first. Frames bind the old version until the revision is adopted.
			const auto current = a_import->ownsBacking ? a_import->backing.lock() : nullptr;
			if (current)
				RenderGraph::ImageRegistry::Retire(current.get());
			auto& runtime = RenderGraphRuntime::Get();
			auto next = RenderGraph::ImportGraphTexture(org::host::Device(*runtime.Host()), a_import->info, merged, a_import->id.c_str());
			std::shared_ptr<const void> owner = a_import;
			if (a_import->slot)
				owner = HeldTexture(a_import->texture.get(), true);
			if (!next || JoinSlot(slot, next, a_import->info, a_import->info, std::move(owner), a_import->id, "", a_caller) != Joined::Version) {
				if (next)
					RenderGraph::ImageRegistry::Retire(next.get());
				if (current)
					RenderGraph::ImageRegistry::Register(a_import->image, { current, slot, std::make_shared<const org::TextureDescription>(a_import->views),
																			  "frame anchors", a_import->id, RenderGraph::ImageRegistry::Kind::Import });
				logger::warn("[ORG] frame anchors: {}'s image could not be imported again with the views {} asks for; it keeps the slot's views", a_import->id, a_by);
				return;
			}
			NoteBacking(*a_import, next, true, slot);
			a_import->views = std::move(merged);
			static std::atomic<std::uint32_t> logged{ 0 };
			if (LogImportLine(logged))
				logger::info("[ORG] frame anchors: {}'s slot gets the views {} asks for with the next frame revision: a version of the same image", a_import->id, a_by);
		}

		bool Typeless(DXGI_FORMAT a_format) { return DirectX::IsTypeless(a_format, false); }

		/**
		* @brief Adds an SRV and an RTV wherever the bind flags and a typed format allow them, so that a later importer finds them and no view is
		* added mid-frame. Depth and UAV formats need the caller.
		*/
		void DeclareBindFlagViews(org::TextureDescription& a_desc, const D3D11_TEXTURE2D_DESC& a_texture)
		{
			if (a_desc.hasDSV || (a_texture.BindFlags & D3D11_BIND_DEPTH_STENCIL) || Typeless(a_texture.Format))
				return;
			const auto format = rhi::helpers::ToRHI(a_texture.Format);
			if (format == rhi::Format::Unknown)
				return;
			if (!a_desc.hasSRV && (a_texture.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
				a_desc.hasSRV = true;
				a_desc.srvFormat = format;
			}
			if (!a_desc.hasRTV && (a_texture.BindFlags & D3D11_BIND_RENDER_TARGET)) {
				a_desc.hasRTV = true;
				a_desc.rtvFormat = format;
			}
		}

		void ReleaseUnnamed(State& a_state, std::shared_ptr<EngineImport> a_import)
		{
			if (a_import && !NamedElsewhere(a_state, a_import, {})) {
				LetGoOfBacking(*a_import);
				RenderGraphRuntime::Get().ReleaseAfterGpu(std::move(a_import));
			}
		}

		Texture Import(ID3D11Texture2D* a_texture, const std::string& a_id,
			const std::function<org::TextureDescription(const D3D11_TEXTURE2D_DESC&)>& a_describe, const std::source_location& a_caller)
		{
			auto lock = Guard();
			auto& state = Anchors();
			auto& runtime = RenderGraphRuntime::Get();
			if (!a_texture || !runtime.IsActive())
				return {};
			// Before Unwrap, since Identify takes the field handle. A second import's uses would not be ordered with the target owner's.
			if (const auto ref = RenderGraph::Engine::Targets::Identify(static_cast<const ID3D11Resource*>(a_texture))) {
				if (auto slot = RenderGraph::Engine::Targets::Slot(*ref))
					return slot;
			}
			const auto found = state.imports.find(a_id);
			const std::shared_ptr<EngineImport> previous = found != state.imports.end() ? found->second : nullptr;
			D3D11_TEXTURE2D_DESC textureDesc{};
			a_texture->GetDesc(&textureDesc);
			const auto describe = [&](const NativeImageInfo& a_image) {
				auto desc = a_describe(textureDesc);
				desc.isCubemap = (textureDesc.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) != 0;
				DescribeSubresources(desc, a_image);
				return desc;
			};
			if (previous && previous->texture.get() == a_texture) {
				// This caller may ask for views the first one did not.
				EnsureViews(previous, describe(previous->info), a_id, a_caller);
				return Texture(a_id, previous->slot);
			}

			NativeResourceInfo info{};
			if (!RenderGraph::Engine::Native::DescribeResource(a_texture, info) || info.kind != NativeResourceKind::Image) {
				logger::warn("[ORG] frame anchors: {} cannot be described", a_id);
				return {};
			}
			auto desc = describe(info.image);
			const auto image = reinterpret_cast<std::uint64_t>(info.image.image);

			if (auto made = MadeTexture(a_texture, image, desc, a_id))
				return made;

			// A second resource would track the image's state on its own and race on layout moves.
			if (auto shared = FindImage(state, image)) {
				if (shared == previous) {
					// Another handle of the same image.
					EnsureViews(shared, desc, a_id, a_caller);
					shared->texture.copy_from(a_texture);
					return Texture(a_id, shared->slot);
				}
				if (previous && RefusedOutsideAdoption(a_id, fmt::format("moved to the slot of '{}'", shared->id), a_caller))
					return Texture(a_id, previous->slot);
				EnsureViews(shared, desc, a_id, a_caller);
				if (!shared->slot) {
					// A loose slot becomes this id's. Its versions still hold the loose entry.
					auto taken = std::make_shared<EngineImport>(*shared);
					taken->slot = shared->looseSlot.lock();
					taken->looseSlot.reset();
					std::erase_if(state.loose, [&](const std::weak_ptr<EngineImport>& a_entry) { return a_entry.lock() == shared; });
					shared = std::move(taken);
				}
				if (!shared->texture)
					shared->texture.copy_from(a_texture);
				logger::info("[ORG] frame anchors: {} is the image {} has already; it shares that slot", a_id, shared->id);
				state.imports[a_id] = shared;
				Publish(state);
				if (previous) {
					ReleaseUnnamed(state, previous);
					Rebuild(state, kEveryStage, fmt::format("import '{}' now shares the slot of '{}'", a_id, shared->id), true);
				} else if (state.host) {
					RenderGraph::Builds::Ask({ .ids = { std::string(a_id) } }, fmt::format("frame anchors: import '{}' added", a_id));
				}
				return Texture(a_id, shared->slot);
			}

			if (previous && RefusedOutsideAdoption(a_id, "took a new texture", a_caller))
				return Texture(a_id, previous->slot);
			DeclareBindFlagViews(desc, textureDesc);
			bool imported = false;
			auto backing = MakeBacking(info.image, desc, a_id, imported);
			if (!backing)
				return {};
			if (previous && !NamedElsewhere(state, previous, a_id)) {
				// Frames bind the old version until the adoption.
				auto replaced = std::make_shared<EngineImport>();
				replaced->texture = previous->texture;
				const auto joined = JoinSlot(previous->slot, backing, previous->info, info.image, HeldTexture(a_texture, imported, std::move(replaced)), a_id,
					"took a new texture", a_caller);
				if (joined == Joined::Version || joined == Joined::Resized) {
					LetGoOfBacking(*previous);
					NoteBacking(*previous, backing, imported, previous->slot);
					previous->texture.copy_from(a_texture);
					previous->image = image;
					previous->info = info.image;
					previous->views = desc;
					if (joined == Joined::Resized)
						Rebuild(state, kEveryStage, fmt::format("import '{}' resized: passes that took its size are made again", a_id));
					return Texture(a_id, previous->slot);
				}
			}
			auto import = std::make_shared<EngineImport>();
			import->texture.copy_from(a_texture);
			import->slot = org::VersionedTexture::CreateImage(backing, HeldTexture(a_texture, imported));
			import->id = a_id;
			import->image = image;
			import->info = info.image;
			import->views = desc;
			NoteBacking(*import, backing, imported, import->slot);
			auto slot = import->slot;
			state.imports[a_id] = std::move(import);
			ReleaseUnnamed(state, previous);
			Publish(state);
			if (previous)
				Rebuild(state, kEveryStage, fmt::format("import '{}' replaced by another shape class", a_id), true);
			else if (state.host)
				RenderGraph::Builds::Ask({ .ids = { std::string(a_id) } }, fmt::format("frame anchors: import '{}' added", a_id));
			return Texture(a_id, std::move(slot));
		}
	}

	Texture::Texture(std::string a_id, std::shared_ptr<org::VersionedTexture> a_slot) :
		PassResource(std::move(a_slot)), id(std::move(a_id))
	{}

	std::shared_ptr<org::GloballyIndexedResource> Texture::Current() const
	{
		return std::dynamic_pointer_cast<org::GloballyIndexedResource>(Slot() ? Slot()->CurrentResource() : Plain());
	}

	org::GloballyIndexedResource* Texture::operator->() const
	{
		return Current().get();
	}

	std::uint32_t Texture::Width() const { return WidthOf(Current().get()); }
	std::uint32_t Texture::Height() const { return HeightOf(Current().get()); }
	rhi::Format Texture::Format() const
	{
		return ReadBacking(Current().get(), [](const auto& a_texture) { return a_texture.GetFormat(); });
	}
	std::uint64_t Texture::Version() const { return Slot() ? static_cast<const org::IVersionedResource&>(*Slot()).CurrentNumber() : 0; }

	Texture::Size Texture::PreparedSize(const org::FramePreparationContext& a_context) const
	{
		const auto size = SizeIn(a_context);
		if (!size)
			RenderGraph::Fatal("frame anchors", fmt::format("'{}' has no version or no size in the frame being prepared", Slot() ? id : std::string("a plain resource")));
		return *size;
	}

	Texture EngineTexture(TargetRef a_target, const std::source_location& a_caller)
	{
		namespace Targets = RenderGraph::Engine::Targets;
		using Targets::Kind;
		const auto index = static_cast<std::uint32_t>(a_target.index);
		switch (a_target.kind) {
		case Kind::Colour:
		case Kind::ColourCopy:
			if (index >= static_cast<std::uint32_t>(RE::RENDER_TARGET::kTOTAL))
				return {};
			break;
		case Kind::Depth:
			if (index >= static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL))
				return {};
			break;
		case Kind::Cubemap:
			if (index >= static_cast<std::uint32_t>(RE::RENDER_TARGETS_CUBEMAP::kTOTAL))
				return {};
			break;
		default:
			break;
		}
#if !defined(CS_RELEASE_PROFILE)
		// With HDR on the composite overwrites all of kFRAMEBUFFER.
		if (a_target.kind == Kind::Colour && index == static_cast<std::uint32_t>(RE::RENDER_TARGET::kFRAMEBUFFER) && Targets::SetDeclared()) {
			static Util::ReasonLog s_named("[ORG] frame anchors: kFRAMEBUFFER is asked for as an engine target; take it from Engine::UiTargets", spdlog::level::err);
			s_named.Report(fmt::format("{}:{}", a_caller.file_name(), a_caller.line()));
		}
#endif
		// Before the set is declared only a colour target imports.
		if (Targets::SetDeclared())
			return Targets::Slot(a_target);
		if (a_target.kind != Kind::Colour)
			return {};
		auto* renderer = CS_ENGINE_READ(Renderer, globals::game::renderer);
		if (!renderer)
			return {};
		const auto target = renderer->GetRuntimeData().renderTargets[index];
		return Import(REX::W32::AsReal(target.texture), fmt::format("cs.engine.target.{}", index), [&](const D3D11_TEXTURE2D_DESC& a_desc) { return DescribeColour(a_desc, REX::W32::AsReal(target.SRV), REX::W32::AsReal(target.RTV), REX::W32::AsReal(target.UAV)); }, a_caller);
	}

	Texture ImportTexture(std::string_view a_id, const ImportSource& a_source, const std::source_location& a_caller)
	{
		if (a_id.empty())
			return {};
		if (a_source.views)
			return Import(a_source.texture, std::string(a_id), [&](const D3D11_TEXTURE2D_DESC&) { return *a_source.views; }, a_caller);
		// One plain graph resource, read untracked.
		if (a_source.immutable && a_source.texture && RenderGraphRuntime::Get().IsActive()) {
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			if (a_source.srv)
				a_source.srv->GetDesc(&view);
			if (auto exempt = RenderGraph::Engine::Native::ImmutableTextureOf(a_source.texture, a_source.srv ? view.Format : DXGI_FORMAT_UNKNOWN))
				return Texture(std::move(exempt));
		}
		return Import(a_source.texture, std::string(a_id), [&](const D3D11_TEXTURE2D_DESC& a_desc) { return DescribeColour(a_desc, a_source.srv, a_source.rtv, a_source.uav); }, a_caller);
	}

	Texture ShareImage(ID3D11Texture2D* a_texture, const NativeImageInfo& a_image, const org::TextureDescription& a_desc, std::string_view a_name,
		const std::source_location& a_caller)
	{
		auto lock = Guard();
		auto& state = Anchors();
		auto& runtime = RenderGraphRuntime::Get();
		const auto image = reinterpret_cast<std::uint64_t>(a_image.image);
		if (!image || !runtime.IsActive() || !runtime.Host())
			return {};
		// A target the set declares.
		if (const auto entry = RenderGraph::ImageRegistry::Find(image); entry && entry->kind == RenderGraph::ImageRegistry::Kind::Made && entry->slot)
			return Texture(entry->name, entry->slot);
		auto desc = a_desc;
		DescribeSubresources(desc, a_image);
		const std::string name(a_name);
		if (auto made = MadeTexture(a_texture, image, desc, name))
			return made;
		if (auto shared = FindImage(state, image)) {
			EnsureViews(shared, desc, name, a_caller);
			if (auto slot = shared->Slot())
				return Texture(shared->id, std::move(slot));
		}
		auto entry = std::make_shared<EngineImport>();
		entry->texture.copy_from(a_texture);
		entry->id = name;
		entry->image = image;
		entry->info = a_image;
		if (a_texture) {
			D3D11_TEXTURE2D_DESC textureDesc{};
			a_texture->GetDesc(&textureDesc);
			DeclareBindFlagViews(desc, textureDesc);
		}
		bool imported = false;
		auto backing = MakeBacking(a_image, desc, name, imported);
		if (!backing)
			return {};
		entry->views = desc;
		// The version holds the entry and its texture, so the image handle is not reused while the slot lives.
		auto slot = org::VersionedTexture::CreateImage(backing, entry);
		entry->looseSlot = slot;
		NoteBacking(*entry, backing, imported, slot);
		state.loose.push_back(entry);
		return Texture(name, std::move(slot));
	}
}
