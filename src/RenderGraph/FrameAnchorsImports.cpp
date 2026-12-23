// Frame anchors: engine textures imported into the graph. An image has one graph slot. A new texture of the same shape
// under an id becomes that slot's next version, adopted with a frame revision.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameAnchorsInternal.h"
#include "RenderGraph/FrameClock.h"

#include "EngineZones.h"
#include "Globals.h"
#include "RenderGraph/Frame/BoundaryCheck.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/DeclareRegistration.h"
#include "RenderGraph/Frame/EpochRecordings.h"
#include "RenderGraph/Frame/FrameDescription.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Recipe.h"
#include "RenderGraph/Frame/RecipeTable.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/Frame/RevisionRecordings.h"
#include "EnginePorts/LoadingScreen/LoadingScreen.h"
#include "RenderGraph/Native/Native.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/BuildManager.h"
#include "RenderGraph/DxvkImageImport.h"
#include "RenderGraph/ExternalWork.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ImageRegistry.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/SharedConstants.h"
#include "Snapshot/EngineReads.h"
#include "RenderGraph/Testing/GraphFrames.h"
#include "Utils/Hash.h"
#include "Utils/Logging.h"

#include <DirectXTex.h>
#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <Render/LatchBlock.h>
#include <Render/PassExecutionContext.h>
#include <Render/PreparedPass.h>
#include <Render/RunReadback.h>
#include <RenderPasses/Base/RenderGraphPass.h>

#include <Resources/ExternalTextureResource.h>
#include <Resources/PixelBuffer.h>
#include <Resources/TextureDescription.h>
#include <Resources/VersionedTexture.h>
#include <rhi_helpers.h>
#include <unordered_set>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <thread>
#include <condition_variable>
#include <map>
#include <set>
#include <mutex>
#include <optional>
#include <source_location>
#include <typeindex>

namespace FrameAnchors
{
	using namespace detail;

	namespace
	{
		/** @brief The import's description, with its views as their owner made them. Any view may be null. */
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
				// A CPU-side UAV too, so AnchorPasses::Clear can clear it.
				desc.hasNonShaderVisibleUAV = true;
			}
			return desc;
		}

		org::TextureDescription DescribeDepth(const RE::BSGraphics::DepthStencilData& a_target, const D3D11_TEXTURE2D_DESC& a_desc)
		{
			org::TextureDescription desc{};
			desc.contentLifetime = rhi::ContentLifetime::Persistent;
			desc.format = rhi::helpers::ToRHI(a_desc.Format);
			desc.channels = 1;
			if (a_target.views[0]) {
				D3D11_DEPTH_STENCIL_VIEW_DESC view{};
				REX::W32::AsReal(a_target.views[0])->GetDesc(&view);
				desc.hasDSV = true;
				desc.dsvFormat = rhi::helpers::ToRHI(view.Format);
				desc.format = desc.dsvFormat;
			}
			if (a_target.depthSRV) {
				D3D11_SHADER_RESOURCE_VIEW_DESC view{};
				REX::W32::AsReal(a_target.depthSRV)->GetDesc(&view);
				desc.hasSRV = true;
				desc.srvFormat = rhi::helpers::ToRHI(view.Format);
			}
			return desc;
		}

		/** @brief Width, height and format of a version's backing, whether imported or made by ORG. */
		std::uint32_t WidthOf(const org::Resource* a_resource)
		{
			if (const auto* external = dynamic_cast<const org::ExternalTextureResource*>(a_resource))
				return external->GetWidth();
			if (const auto* texture = dynamic_cast<const org::PixelBuffer*>(a_resource))
				return texture->GetWidth();
			return 0;
		}

		std::uint32_t HeightOf(const org::Resource* a_resource)
		{
			if (const auto* external = dynamic_cast<const org::ExternalTextureResource*>(a_resource))
				return external->GetHeight();
			if (const auto* texture = dynamic_cast<const org::PixelBuffer*>(a_resource))
				return texture->GetHeight();
			return 0;
		}

		rhi::Format FormatOf(const org::Resource* a_resource)
		{
			if (const auto* external = dynamic_cast<const org::ExternalTextureResource*>(a_resource))
				return external->GetFormat();
			if (const auto* texture = dynamic_cast<const org::PixelBuffer*>(a_resource))
				return texture->GetFormat();
			return rhi::Format::Unknown;
		}

		/** @brief A view's format as the backing makes it. An unnamed one is the description's own format. */
		rhi::Format ViewFormat(rhi::Format a_view, const org::TextureDescription& a_desc)
		{
			return a_view != rhi::Format::Unknown ? a_view : a_desc.format;
		}

		/** @brief Whether a backing view serves a requested one. An unnamed format asks for any. */
		bool HasView(bool a_have, rhi::Format a_haveFormat, bool a_want, rhi::Format a_wantFormat)
		{
			return !a_want || (a_have && (a_wantFormat == rhi::Format::Unknown || a_haveFormat == a_wantFormat));
		}

		/** @brief Whether a backing described by a_have has every view a_want asks for, in its format. */
		bool Covers(const org::TextureDescription& a_have, const org::TextureDescription& a_want)
		{
			return HasView(a_have.hasSRV, ViewFormat(a_have.srvFormat, a_have), a_want.hasSRV, a_want.srvFormat) &&
			       HasView(a_have.hasRTV, ViewFormat(a_have.rtvFormat, a_have), a_want.hasRTV, a_want.rtvFormat) &&
			       HasView(a_have.hasDSV, ViewFormat(a_have.dsvFormat, a_have), a_want.hasDSV, a_want.dsvFormat) &&
			       HasView(a_have.hasUAV, ViewFormat(a_have.uavFormat, a_have), a_want.hasUAV, a_want.uavFormat) &&
			       (!a_want.hasNonShaderVisibleUAV || a_have.hasNonShaderVisibleUAV) && (!a_want.isCubemap || a_have.isCubemap);
		}

		/** @brief a_have plus the views of a_want it lacks. Its format stays a_have's, so the shape class is the same.
		*  A view both have in different formats keeps a_have's, and a_conflict names it. */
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

		/** @brief a_desc's subresources from the image, the same for every importer. Slices form cubes when a_desc asks for a cube. */
		void DescribeSubresources(org::TextureDescription& a_desc, const DxvkOrgInteropImageInfo& a_image)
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

		/** @brief Limits each kind of import line to the first 16, since they repeat when a texture is made again. */
		bool LogImportLine(std::atomic<std::uint32_t>& a_count)
		{
			return a_count.fetch_add(1, std::memory_order_relaxed) < 16;
		}

		/**
		* @brief The backing of a new slot for a_image. This is the one place an image becomes a graph resource. Null on failure.
		* Native mode uses the image's graph-owned texture, which already has every view its bind flags allow. a_imported says
		* whether the backing is the anchors' own import (registered in ImageRegistry by ImportDxvkTexture) or native's texture.
		*/
		std::shared_ptr<org::GloballyIndexedResource> MakeBacking(const DxvkOrgInteropImageInfo& a_image,
			org::TextureDescription& a_desc, const std::string& a_id, bool& a_imported)
		{
			auto& runtime = RenderGraphRuntime::Get();
			const auto image = reinterpret_cast<std::uint64_t>(a_image.image);
			a_imported = false;
			if (RenderGraph::Engine::Native::Active()) {
				// A tracked texture's graph resource, registered when native mode made it.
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
			}
			DescribeSubresources(a_desc, a_image);
			auto resource = RenderGraph::ImportDxvkTexture(org::host::Device(*runtime.Host()), a_image, a_desc, a_id.c_str());
			if (!resource)
				logger::warn("[ORG] frame anchors: {} could not be imported", a_id);
			a_imported = resource != nullptr;
			return resource;
		}

		/**
		* @brief The graph resource ORG already made for this image, such as a twin's export or an engine texture.
		* Null when there is none or it lacks a requested view. The caller then imports the image.
		*/
		Texture MadeTexture(ID3D11Texture2D* a_texture, std::uint64_t a_image, const org::TextureDescription& a_desc, std::string_view a_by)
		{
			// Native mode makes an exempt texture's graph resource on its first lookup. Look it up first so the image keeps one resource.
			if (a_texture && RenderGraph::Engine::Native::Active() && !a_desc.hasRTV && !a_desc.hasUAV && !a_desc.hasDSV)
				(void)RenderGraph::Engine::Native::ImmutableTextureOf(a_texture, DXGI_FORMAT_UNKNOWN);
			auto made = RenderGraph::ImageRegistry::Find(a_image);
			if (!made || made->kind != RenderGraph::ImageRegistry::Kind::Made)
				return {};
			// A slot that moved on to another version no longer stands for this resource.
			if (made->slot && made->slot->CurrentResource() != made->resource)
				made->slot.reset();
			if (made->views && !Covers(*made->views, a_desc)) {
				// Importing the image again would make a second live graph resource of it, which ImageRegistry refuses.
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

		/** @brief How a new backing joined an import's slot. */
		enum class Joined : std::uint8_t
		{
			Version, // the slot's next version, same size, pending in the revision being prepared. Nothing is rebuilt
			Resized, // the slot's next version, new size, pending. Passes that read the size at build are made again
			NewShape, // new format, mip or slice count. A new slot, and graphs using the old one rebuild
			Refused, // asked for outside the adoption point: a tap error, and the slot keeps its version
		};

		/** @brief Where an import call came from, for its errors: "Features/Foo.cpp:12 (Bar)". */
		std::string CallerText(const std::source_location& a_caller)
		{
			std::string_view file = a_caller.file_name();
			for (const std::string_view root : { "src\\", "src/" })
				if (const auto at = file.rfind(root); at != std::string_view::npos) {
					file.remove_prefix(at + root.size());
					break;
				}
			return fmt::format("{}:{} ({})", file, a_caller.line(), a_caller.function_name());
		}

		/**
		* @brief An import may change its texture or views only inside the frame's adoption point, where declared clients' keys run.
		* Elsewhere the change was discovered mid-frame: a tap error naming the import and its caller. Returns whether it is refused.
		*/
		bool RefusedOutsideAdoption(std::string_view a_id, std::string_view a_change, const std::source_location& a_caller)
		{
			if (RenderGraph::Frame::Boundary::InAdoptionPoint())
				return false;
			RenderGraph::Frame::Driver::NoteTapError(RenderGraph::Frame::Driver::TapError::OutsideAdoption, RenderGraph::Frame::SegmentId::Count,
				fmt::format("the import '{}' {} at {}, outside the frame's adoption point. An import changes only when a frame revision starts: "
							"import it in a declared client's key, with the variable it follows as a dependency",
					a_id, a_change, CallerText(a_caller)));
			return true;
		}

		/** @brief Whether two images can be versions of one slot: the same format, mip count and slice count. */
		bool SameShapeClass(const DxvkOrgInteropImageInfo& a_left, const DxvkOrgInteropImageInfo& a_right)
		{
			return a_left.format == a_right.format && (std::max)(a_left.mipLevels, 1u) == (std::max)(a_right.mipLevels, 1u) &&
			       (std::max)(a_left.arrayLayers, 1u) == (std::max)(a_right.arrayLayers, 1u);
		}

		/**
		* @brief a_next as a_slot's next version, if the shape class matches. Inside the adoption point only: the version is pending
		* in the revision being prepared, recorded with it and adopted with it (Revision::PublishTexture). a_owner keeps it alive.
		*/
		Joined JoinSlot(const std::shared_ptr<org::VersionedTexture>& a_slot, std::shared_ptr<org::GloballyIndexedResource> a_next,
			const DxvkOrgInteropImageInfo& a_from, const DxvkOrgInteropImageInfo& a_to, std::shared_ptr<const void> a_owner, std::string_view a_id,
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

		/**
		* @brief The import whose slot ImageRegistry names for a_image: an id import or a held loose slot. Null if none.
		* The registry entry of each import's backing carries its slot (NoteBacking).
		*/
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

		/** @brief a_backing is a_import's current version: its ImageRegistry entry takes a_slot, so FindImage finds the import by image. */
		void NoteBacking(EngineImport& a_import, const std::shared_ptr<org::GloballyIndexedResource>& a_backing, bool a_imported,
			const std::shared_ptr<org::VersionedTexture>& a_slot)
		{
			a_import.backing = a_backing;
			a_import.ownsBacking = a_imported;
			RenderGraph::ImageRegistry::SetSlot(a_backing.get(), a_slot);
		}

		/**
		* @brief The anchors stop following a_import's backing, before its image can go. Their own import is retired. Native's texture
		* stays registered and only loses the slot. Frames may still finish with either.
		*/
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
			if (const auto entry = RenderGraph::ImageRegistry::Find(a_import.image); entry && entry->resource == backing && entry->slot == a_import.Slot())
				RenderGraph::ImageRegistry::SetSlot(backing.get(), nullptr);
		}

		/** @brief Whether an id other than a_except names a_import. */
		bool NamedElsewhere(const State& a_state, const std::shared_ptr<EngineImport>& a_import, std::string_view a_except)
		{
			return std::ranges::any_of(a_state.imports, [&](const auto& a_entry) { return a_entry.first != a_except && a_entry.second == a_import; });
		}

		/**
		* @brief An owner for a slot version over the anchors' own import, which does not own its image: the D3D11 texture does. The
		* version holds it, so a graph or a kept build still naming the slot after the id moved on never names a released image.
		* Null for native's graph-owned texture, which owns its image.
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

		/**
		* @brief Makes a_import's slot serve a_want's views too. The first import declared every view the bind flags allow, so this
		* is only for a view in another format or one the flags do not give. Inside the adoption point the image is imported again
		* with the views as a pending version. Outside it is a tap error. Passes keep declaring the slot, so nothing is rebuilt.
		*/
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
			// Native mode's graph-owned texture already has every view its bind flags allow. A new import would only duplicate it.
			if (dynamic_cast<const org::PixelBuffer*>(old.get())) {
				static std::atomic<std::uint32_t> logged{ 0 };
				if (LogImportLine(logged))
					logger::warn("[ORG] frame anchors: {} asks {}'s graph-owned texture for a view its bind flags do not allow; it keeps its views", a_by, a_import->id);
				return;
			}
			if (RefusedOutsideAdoption(a_import->id, fmt::format("was asked by {} for views its slot lacks", a_by), a_caller))
				return;
			DescribeSubresources(merged, a_import->info);
			// The image has one live graph resource, so the current one is retired before the image is imported again.
			// Frames still bind the old version until the revision is adopted.
			const auto current = a_import->ownsBacking ? a_import->backing.lock() : nullptr;
			if (current)
				RenderGraph::ImageRegistry::Retire(current.get());
			auto& runtime = RenderGraphRuntime::Get();
			auto next = RenderGraph::ImportDxvkTexture(org::host::Device(*runtime.Host()), a_import->info, merged, a_import->id.c_str());
			// A loose slot's versions keep its entry, and with it the D3D11 texture.
			std::shared_ptr<const void> owner;
			if (!a_import->slot)
				owner = a_import;
			else
				owner = HeldTexture(a_import->texture.get(), true);
			if (!next || JoinSlot(slot, next, a_import->info, a_import->info, std::move(owner), a_import->id, "", a_caller) != Joined::Version) {
				// The current version stays the image's graph resource.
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

		/** @brief Whether a DXGI format is typeless, so a view's format cannot be taken from it. */
		bool Typeless(DXGI_FORMAT a_format) { return DirectX::IsTypeless(a_format, false); }

		/**
		* @brief The views declared at an image's first import: the caller's, plus an SRV and an RTV wherever the bind
		* flags allow them and the texture's format is typed. Then a later importer of the image asking for those finds them, and no
		* view is added mid-frame. Depth textures and UAVs keep only the views the caller names, since their formats need the caller.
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

		/** @brief Drops a_import once nothing names it. Its backing leaves ImageRegistry now, and its D3D11 texture goes once D3D11 is done with it. */
		void ReleaseUnnamed(State& a_state, std::shared_ptr<EngineImport> a_import)
		{
			if (a_import && !NamedElsewhere(a_state, a_import, {})) {
				LetGoOfBacking(*a_import);
				RenderGraphRuntime::Get().ReleaseAfterD3D11(std::move(a_import));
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
			// An engine target the set declares returns its slot. Identify takes the field handle, so this comes before Unwrap.
			// A second import would make a resource whose uses the graph does not order with the owner's.
			if (const auto ref = RenderGraph::Engine::Targets::Identify(static_cast<const ID3D11Resource*>(a_texture))) {
				if (auto slot = RenderGraph::Engine::Targets::Slot(*ref))
					return slot;
			}
			// Import DXVK's own texture, never a tripwire handle. Native mode has no DXVK texture under its handles.
			if (!RenderGraph::Engine::Native::Active())
				a_texture = RenderGraph::Engine::Tripwire::Unwrap(a_texture);
			const auto found = state.imports.find(a_id);
			const std::shared_ptr<EngineImport> previous = found != state.imports.end() ? found->second : nullptr;
			if (previous && previous->texture.get() == a_texture) {
				// The same texture again. This caller may ask for views the first one did not.
				D3D11_TEXTURE2D_DESC textureDesc{};
				a_texture->GetDesc(&textureDesc);
				auto desc = a_describe(textureDesc);
				desc.isCubemap = (textureDesc.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) != 0;
				DescribeSubresources(desc, previous->info);
				EnsureViews(previous, desc, a_id, a_caller);
				return Texture(a_id, previous->slot);
			}

			DxvkOrgInteropResourceInfo info{};
			if (!runtime.DescribeResource(a_texture, info) || info.kind != DXVK_ORG_INTEROP_RESOURCE_IMAGE) {
				logger::warn("[ORG] frame anchors: {} cannot be described", a_id);
				return {};
			}
			D3D11_TEXTURE2D_DESC textureDesc{};
			a_texture->GetDesc(&textureDesc);
			auto desc = a_describe(textureDesc);
			// A cube's SRV is a cube view, and arraySize counts cubes.
			desc.isCubemap = (textureDesc.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) != 0;
			DescribeSubresources(desc, info.image);
			const auto image = reinterpret_cast<std::uint64_t>(info.image.image);

			// An image ORG already made a graph resource for. The id keeps its slot, and this texture is not a version of it.
			if (auto made = MadeTexture(a_texture, image, desc, a_id))
				return made;

			// One image, one graph resource, whoever imported it first.
			// Two resources would each track the image's state and race on layout moves.
			if (auto shared = FindImage(state, image)) {
				if (shared == previous) {
					// The same image under another handle (a port's handle around it).
					EnsureViews(shared, desc, a_id, a_caller);
					shared->texture.copy_from(a_texture);
					return Texture(a_id, shared->slot);
				}
				// The id moves to another import's slot: a new slot for its readers, so it must come with a revision.
				if (previous && RefusedOutsideAdoption(a_id, fmt::format("moved to the slot of '{}'", shared->id), a_caller))
					return Texture(a_id, previous->slot);
				EnsureViews(shared, desc, a_id, a_caller);
				if (!shared->slot) {
					// A loose slot from ShareImage becomes this id's. The loose entry stays its versions' owner, since they hold it.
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
					Rebuild(state, ~0u, fmt::format("import '{}' now shares the slot of '{}'", a_id, shared->id), true);
				} else if (state.host) {
					RenderGraph::Builds::Ask({ .ids = { std::string(a_id) } }, fmt::format("frame anchors: import '{}' added", a_id));
				}
				return Texture(a_id, shared->slot);
			}

			// A new texture under an id is a change of the id: only inside the adoption point.
			if (previous && RefusedOutsideAdoption(a_id, "took a new texture", a_caller))
				return Texture(a_id, previous->slot);
			// The image's views are declared now, for every importer to come.
			DeclareBindFlagViews(desc, textureDesc);
			bool imported = false;
			auto backing = MakeBacking(info.image, desc, a_id, imported);
			if (!backing)
				return {};
			// A new texture for an id that alone names its slot becomes the slot's next version, pending in the revision being
			// prepared. A shared slot stays with the other id.
			if (previous && !NamedElsewhere(state, previous, a_id)) {
				// The replaced D3D11 texture lives until the new version goes, since frames bind the old one until the adoption.
				// The entry's destructor sends the texture to the render thread.
				auto replaced = std::make_shared<EngineImport>();
				replaced->texture = std::move(previous->texture);
				const auto joined = JoinSlot(previous->slot, backing, previous->info, info.image, HeldTexture(a_texture, imported, std::move(replaced)), a_id,
					"took a new texture", a_caller);
				if (joined == Joined::Version || joined == Joined::Resized) {
					// The old image's backing leaves ImageRegistry, and the new one carries the slot.
					LetGoOfBacking(*previous);
					NoteBacking(*previous, backing, imported, previous->slot);
					previous->texture.copy_from(a_texture);
					previous->image = image;
					previous->info = info.image;
					previous->views = desc;
					if (joined == Joined::Resized)
						Rebuild(state, ~0u, fmt::format("import '{}' resized: passes that took its size are made again", a_id));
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
			// A new shape class is a new slot, so every graph holding the old one is rebuilt off the render thread.
			if (previous)
				Rebuild(state, ~0u, fmt::format("import '{}' replaced by another shape class", a_id), true);
			else if (state.host)
				RenderGraph::Builds::Ask({ .ids = { std::string(a_id) } }, fmt::format("frame anchors: import '{}' added", a_id));
			return Texture(a_id, std::move(slot));
		}
	}

	Texture::Texture(std::string a_id, std::shared_ptr<org::VersionedTexture> a_slot) :
		id(std::move(a_id)), slot(std::move(a_slot))
	{}

	std::shared_ptr<org::GloballyIndexedResource> Texture::Current() const
	{
		return std::dynamic_pointer_cast<org::GloballyIndexedResource>(slot ? slot->CurrentResource() : plain);
	}

	org::GloballyIndexedResource* Texture::operator->() const
	{
		// The slot keeps its current version alive until the render thread publishes the next one.
		return Current().get();
	}

	std::uint32_t Texture::Width() const { return WidthOf(Current().get()); }
	std::uint32_t Texture::Height() const { return HeightOf(Current().get()); }
	rhi::Format Texture::Format() const { return FormatOf(Current().get()); }
	std::uint64_t Texture::Version() const { return slot ? static_cast<const org::IVersionedResource&>(*slot).CurrentNumber() : 0; }

	Texture::Size Texture::PreparedSize(const org::FramePreparationContext& a_context) const
	{
		// The version ORG binds for this preparation (VersionedResource::SelectVersion): the one the host data's revision names,
		// else the current one.
		std::shared_ptr<org::Resource> bound = plain;
		if (slot) {
			std::shared_ptr<const org::TextureVersion> version;
			if (a_context.preparationData)
				if (const auto* versions = a_context.preparationData->Get<org::IResourceVersions>())
					version = versions->FindTexture(*slot);
			if (!version)
				version = slot->Current();
			if (!version || !version->resource)
				RenderGraph::Fatal("frame anchors", fmt::format("'{}' has no version for the frame being prepared", id));
			bound = version->resource;
		}
		const Size size{ WidthOf(bound.get()), HeightOf(bound.get()) };
		if (!size.width || !size.height)
			RenderGraph::Fatal("frame anchors", fmt::format("'{}' has no size in the frame being prepared", slot ? id : std::string("a plain resource")));
		return size;
	}

	const org::IResourceResolver* Texture::DeclaredResolver() const
	{
		return slot.get();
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
		// With HDR on, the composite writes all of kFRAMEBUFFER, so what draws there before it is lost. UiTargets knows the frame's target.
		if (a_target.kind == Kind::Colour && index == static_cast<std::uint32_t>(RE::RENDER_TARGET::kFRAMEBUFFER) && Targets::SetDeclared()) {
			static Util::ReasonLog s_named("[ORG] frame anchors: kFRAMEBUFFER is asked for as an engine target; take it from Engine::UiTargets", spdlog::level::err);
			s_named.Report(fmt::format("{}:{}", a_caller.file_name(), a_caller.line()));
		}
#endif
		// The engine target set's declared slot, stable for the session. Only the engine's own colour targets (mip-generating ones)
		// import, and so does any colour target before the set is declared.
		const bool imported = a_target.kind == Kind::Colour && (!Targets::SetDeclared() || Targets::EngineOwned(Targets::Colour(index)));
		if (!imported)
			return Targets::SetDeclared() ? Targets::Slot(a_target) : Texture{};
		auto* renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
		if (!renderer)
			return {};
		const auto target = renderer->GetRuntimeData().renderTargets[index];
		return Import(REX::W32::AsReal(target.texture), fmt::format("cs.engine.target.{}", index),
			[&](const D3D11_TEXTURE2D_DESC& a_desc) { return DescribeColour(a_desc, REX::W32::AsReal(target.SRV), REX::W32::AsReal(target.RTV), REX::W32::AsReal(target.UAV)); }, a_caller);
	}

	std::uint32_t EngineDepthOf(ID3D11ShaderResourceView* a_view)
	{
		namespace Tripwire = RenderGraph::Engine::Tripwire;
		namespace Targets = RenderGraph::Engine::Targets;
		if (!a_view)
			return UINT32_MAX;
		if (Tripwire::IsHandle(a_view)) {
			const auto target = Targets::Identify(static_cast<const ID3D11View*>(a_view));
			return target && target->kind == Targets::Kind::Depth ? target->index : UINT32_MAX;
		}
		winrt::com_ptr<ID3D11Resource> resource;
		a_view->GetResource(resource.put());
		if (!resource)
			return UINT32_MAX;
		const auto& depthStencils = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetDepthStencilData().depthStencils;
		for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL); ++i)
			if (depthStencils[i].texture && Tripwire::Unwrap(depthStencils[i].texture) == Tripwire::Unwrap(static_cast<ID3D11Texture2D*>(resource.get())))
				return i;
		return UINT32_MAX;
	}

	Texture ImportDepthView(std::string_view a_id, ID3D11ShaderResourceView* a_view, const std::source_location& a_caller)
	{
		if (!a_view)
			return nullptr;
		winrt::com_ptr<ID3D11Resource> resource;
		a_view->GetResource(resource.put());
		auto texture = resource.try_as<ID3D11Texture2D>();
		if (!texture)
			return nullptr;
		RE::BSGraphics::DepthStencilData target{};
		target.texture = REX::W32::AsW32(texture.get());
		target.depthSRV = REX::W32::AsW32(a_view);
		return ImportTexture(a_id, { .depth = &target }, a_caller);
	}

	Texture ImportTexture(std::string_view a_id, const ImportSource& a_source, const std::source_location& a_caller)
	{
		if (a_id.empty())
			return {};
		if (a_source.depth) {
			const auto& depth = *a_source.depth;
			return Import(REX::W32::AsReal(depth.texture), std::string(a_id), [&](const D3D11_TEXTURE2D_DESC& a_desc) { return DescribeDepth(depth, a_desc); }, a_caller);
		}
		if (a_source.views)
			return Import(a_source.texture, std::string(a_id), [&](const D3D11_TEXTURE2D_DESC&) { return *a_source.views; }, a_caller);
		// Native mode: an immutable texture is one plain graph resource, read untracked. No build is needed.
		if (a_source.immutable && RenderGraph::Engine::Native::Active() && a_source.texture && RenderGraphRuntime::Get().IsActive()) {
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			if (a_source.srv)
				a_source.srv->GetDesc(&view);
			if (auto exempt = RenderGraph::Engine::Native::ImmutableTextureOf(a_source.texture, a_source.srv ? view.Format : DXGI_FORMAT_UNKNOWN))
				return Texture(std::move(exempt));
		}
		return Import(a_source.texture, std::string(a_id),
			[&](const D3D11_TEXTURE2D_DESC& a_desc) { return DescribeColour(a_desc, a_source.srv, a_source.rtv, a_source.uav); }, a_caller);
	}

	Texture ShareImage(ID3D11Texture2D* a_texture, const DxvkOrgInteropImageInfo& a_image, const org::TextureDescription& a_desc, std::string_view a_name,
		const std::source_location& a_caller)
	{
		auto lock = Guard();
		auto& state = Anchors();
		auto& runtime = RenderGraphRuntime::Get();
		const auto image = reinterpret_cast<std::uint64_t>(a_image.image);
		if (!image || !runtime.IsActive() || !runtime.Host())
			return {};
		// An engine target the set declares is registered in ImageRegistry with its slot (GraphResources' export).
		if (const auto entry = RenderGraph::ImageRegistry::Find(image); entry && entry->kind == RenderGraph::ImageRegistry::Kind::Made && entry->slot)
			return Texture(entry->name, entry->slot);
		auto desc = a_desc;
		DescribeSubresources(desc, a_image);
		const std::string name(a_name);
		// An image ORG already made a graph resource for, such as a versioned twin's slot.
		if (auto made = MadeTexture(a_texture, image, desc, name))
			return made;
		// The slot an importer already made for the image, with the caller's views added when it lacks one.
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
		// The image's views are declared now, for every importer to come.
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
		// The version keeps the entry and its D3D11 texture alive, so the image handle is not reused while the slot lives.
		auto slot = org::VersionedTexture::CreateImage(backing, entry);
		entry->looseSlot = slot;
		NoteBacking(*entry, backing, imported, slot);
		state.loose.push_back(entry);
		return Texture(name, std::move(slot));
	}
}
