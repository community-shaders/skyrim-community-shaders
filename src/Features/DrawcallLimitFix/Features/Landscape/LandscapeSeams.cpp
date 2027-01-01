// The seams' resources are per quad. The shading row holds the borrowed textures' descriptors, so terrain batches stay whole. Its slot 1
// names the quad's data and weights in a quad table, a frame-value pool read at t39 (WordOf).
#include "EngineFixes/LandscapeSeamsFix.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/DrawcallLimitFix/Features/Landscape/Landscape.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/FrameRowSets.h"
#include "SceneRenderer/Extensions/NamedRows.h"
#include "SceneRenderer/Extensions/ShadingFields.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Runtime/KeptState.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "SceneRenderer/Shading/MaterialWrites.h"
#include "Utils/Zones.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <cstring>
#include <fmt/ranges.h>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace DCLF::Features::Landscape
{
	namespace
	{
		// The shading row's textures, then the borrowed layers' height maps.
		constexpr std::size_t kHeightViews = LandscapeSeamsFix::NumPSTextures;
		constexpr std::size_t kViews = kHeightViews + LandscapeSeamsFix::MaxExtraLayers;

		struct Captured
		{
			std::shared_ptr<const LandscapeSeamsFix::Resources> source;
			std::array<GpuTextures::Binding, kViews> bindings;
			std::array<ID3D11ShaderResourceView*, kViews> views{};
			std::array<ID3D11ShaderResourceView*, kViews> wanted{};  // the last capture's, also those a quad still waits for
			const RE::BSGeometry* geometry = nullptr;
			std::uint32_t row = 0;  // 0 for none
			// The last value put while every texture was bound. A quad rebuilt for a neighbour's land keeps drawing it until the new ones are.
			std::array<float, Api::kShadingFieldValueFloats> value{};
			std::shared_ptr<const void> sealed;
			std::uint64_t version = 0;  // value's (LandscapeSeamsDrawn)
			bool complete = false;
		};
		constexpr std::size_t kDataSlot = 1;
		constexpr std::size_t kFirstTexture = 2;  // slot 0 is unused
		using QuadData = LandscapeSeamsFix::QuadData;

		// An array of blocks, since a quad is larger than a structured element may be: its data, then its vertices' weights, two vertices a
		// block. Block 0 is unused.
		using SeamBlock = std::array<std::uint32_t, 4>;
		using VertexWeights = decltype(LandscapeSeamsFix::Resources::weights)::value_type;
		constexpr std::uint32_t kDataBlocks = sizeof(QuadData) / sizeof(SeamBlock);
		constexpr std::uint32_t kVerticesPerBlock = sizeof(SeamBlock) / sizeof(VertexWeights);
		constexpr std::uint32_t kQuadBlocks = kDataBlocks + (LandscapeSeamsFix::GridVertices + kVerticesPerBlock - 1) / kVerticesPerBlock;
		static_assert(sizeof(QuadData) == 96 && sizeof(SeamBlock) == 16 && sizeof(VertexWeights) == 8);
		/** @brief A quad's last block, so a table that holds the block holds the whole quad. 0 for none. */
		constexpr std::uint32_t WordOf(std::uint32_t a_row) { return a_row * kQuadBlocks; }
		constexpr std::uint32_t FirstBlockOf(std::uint32_t a_row) { return WordOf(a_row) - (kQuadBlocks - 1); }

		struct QuadRow
		{
			std::shared_ptr<const LandscapeSeamsFix::Resources> source;  // held so its address, the row's key, is not reused
			std::uint32_t users = 0;
		};

		// Game thread.
		struct QuadTable
		{
			std::vector<QuadRow> rows = std::vector<QuadRow>(1);
			Api::NamedRows named;
			std::unordered_map<const LandscapeSeamsFix::Resources*, std::uint32_t> rowOf;
			std::vector<std::pair<std::uint32_t, std::shared_ptr<const LandscapeSeamsFix::Resources>>> unsent;
		};
		QuadTable table;

		/** @brief Nullopt when the source is new and has to wait for a row. */
		std::optional<std::uint32_t> AcquireRow(const std::shared_ptr<const LandscapeSeamsFix::Resources>& a_source)
		{
			if (const auto it = table.rowOf.find(a_source.get()); it != table.rowOf.end()) {
				++table.rows[it->second].users;
				return it->second;
			}
			const auto row = table.named.Take(reinterpret_cast<std::uintptr_t>(a_source.get()));
			if (!row)
				return std::nullopt;
			if (*row >= table.rows.size())
				table.rows.resize(std::size_t(*row) + 1);
			table.rows[*row] = { a_source, 1 };
			table.rowOf.emplace(a_source.get(), *row);
			table.unsent.emplace_back(*row, a_source);
			return row;
		}

		// The row keeps its bytes until no render can draw a slot that named it.
		void ReleaseRow(std::uint32_t a_row)
		{
			if (!a_row || --table.rows[a_row].users)
				return;
			table.rowOf.erase(table.rows[a_row].source.get());
			table.rows[a_row].source.reset();
			table.named.Release(a_row);
		}
		using Views = std::array<ID3D11ShaderResourceView*, kViews>;
		std::unordered_set<std::uint32_t> candidates;
		std::unordered_map<std::uint32_t, Captured> captured;
		std::uint64_t valueVersions = 0;
		bool drawnMoved = false;  // since the last ReportDrawn
		// While it holds, a captured quad can only change through its slot's object, or a texture view that moved, loaded or was answered.
		std::uint64_t seamsChanges = ~0ull;
		std::uint64_t relocationCursor = 0;
		std::vector<ID3D11ShaderResourceView*> changedViews;  // moved, or their binding answered, since the last capture
		std::vector<std::uint32_t> dirty;                     // slots to capture again this frame
		std::vector<std::uint32_t> waitingSlots;              // the last capture's quads that wait for a row
		// Why quads were captured again, for the zone's text: new, source, views, forced, invalid, superseded.
		std::array<std::uint32_t, 6> reasons{};
		// This frame's quads that still draw their last value while a new source's textures load.
		std::uint32_t heldSources = 0;
		// By texture slot.
		std::array<std::uint32_t, kViews> invalidSlots{};

		/**
		 * @brief An import can take milliseconds, so the capture asks the import lane (GpuTextures::Request), and a quad has no seams until every
		 * texture is bound. The view is held so its address, the key, is not reused while cached.
		 */
		struct ViewBinding
		{
			winrt::com_ptr<ID3D11ShaderResourceView> view;
			GpuTextures::Binding binding;  // kInvalid until the first reply
			bool asked = false;
			bool refused = false;    // the import failed: asked again only once the view moved
			std::uint32_t used = 0;  // the capture that last used it
		};
		constexpr std::uint32_t kViewEvictAfter = 300;  // in captures. Only memory depends on this number, never the picture.
		struct ViewBindings
		{
			GpuTextures::Replies replies;
			MaterialWrites::TextureLoads loads;
			std::uint32_t captures = 0;
			std::unordered_map<ID3D11ShaderResourceView*, ViewBinding> views;
		};
		ViewBindings& Bindings()
		{
			static auto* bindings = new ViewBindings;  // the import lane may answer while the process ends
			return *bindings;
		}

		/** @brief Lists the answered views, whose quads are captured again. A failed import leaves the binding invalid. */
		void DrainReplies(std::vector<ID3D11ShaderResourceView*>& a_answered)
		{
			auto& state = Bindings();
			state.replies.Drain([&](GpuTextures::Reply&& a_reply) {
				const auto it = state.views.find(a_reply.view);
				if (it == state.views.end())
					return;
				it->second.asked = false;
				// Superseded: it loaded meanwhile, and the capture asks again.
				it->second.refused = a_reply.answer == Util::Answer::Never && !GpuTextures::Superseded(a_reply.binding.owner.get());
				if (it->second.refused)
					return;
				a_answered.push_back(a_reply.view);
				// Moved meanwhile: the capture asks again.
				if (GpuTextures::Superseded(a_reply.binding.owner.get()))
					return;
				it->second.binding = GpuTextures::Get().OfKind(std::move(a_reply.binding), GpuTextures::ViewKind::Texture2D);
			});
		}

		/**
		 * @brief While the view is asked for, a_held (the quad's last binding of it) is kept and marked pending: a superseded window still reads
		 * the same texture at its old detail. Null views read zero.
		 */
		GpuTextures::Binding BindView(ID3D11ShaderResourceView* a_view, const GpuTextures::Binding* a_held)
		{
			auto& textures = GpuTextures::Get();
			if (!a_view)
				return { .index = textures.NullIndex() };
			auto& state = Bindings();
			auto [it, inserted] = state.views.try_emplace(a_view);
			auto& entry = it->second;
			if (inserted)
				entry.view.copy_from(a_view);
			entry.used = state.captures;
			const bool bound = entry.binding.index != GpuTextures::kInvalid && !GpuTextures::Superseded(entry.binding.owner.get());
			if (!bound && !entry.asked && !entry.refused) {
				entry.binding = {};
				textures.Request(a_view, GpuTextures::Tag(GpuTextures::Source::FrameSlot, LandscapeSeamsFix::FirstPSTexture), state.replies, 0);
				entry.asked = true;
			}
			if (bound)
				return entry.binding;
			if (a_held && a_held->index != GpuTextures::kInvalid && a_held->owner) {
				auto held = *a_held;
				held.pending = true;
				return held;
			}
			return {};
		}

		struct SourceViews
		{
			Views views{};
			std::bitset<kViews> loading;  // a texture without a view yet. The other null views are of layers that have no such texture.
		};

		/** @brief A texture the engine has not loaded yet is watched, and its load captures the quads again. */
		SourceViews ViewsOf(const LandscapeSeamsFix::Resources& a_source)
		{
			SourceViews out;
			// The slots before kFirstTexture stay null, since the quad table holds the data and the weights.
			const auto take = [&](std::size_t a_slot, const RE::NiSourceTexturePtr& a_texture) {
				if (!a_texture)
					return;
				auto* view = MaterialPort::ViewOf(a_texture.get());
				if (!view) {
					MaterialWrites::WatchTextureLoad(a_texture.get(), Bindings().loads);
					view = MaterialPort::ViewOf(a_texture.get());
				}
				out.views[a_slot] = view;
				out.loading[a_slot] = !view;
			};
			for (std::size_t extra = 0; extra < a_source.extras.size(); ++extra) {
				for (std::size_t t = 0; t < a_source.extras[extra].size(); ++t)
					take(2 + extra * LandscapeSeamsFix::TexturesPerExtra + t, a_source.extras[extra][t]);
				take(kHeightViews + extra, a_source.displacements[extra]);
			}
			return out;
		}

		/**
		 * @brief Puts a borrowed layer's height map (a_word: descriptor index + 1) into the high bits of the layer's first two words. Mirrors
		 * DisplacementOf in LandscapeSeams.hlsli.
		 */
		void PackHeights(std::span<std::uint32_t, LandscapeSeamsFix::NumPSTextures> a_words, std::size_t a_extra, std::uint32_t a_word)
		{
			constexpr std::uint32_t kDescriptorBits = 20;  // DescriptorBits: a device's heap holds at most a million descriptors
			// HeightBits. The values travel as floats, and with bit 30 clear none is a NaN.
			constexpr std::uint32_t kHeightBits = 10;
			const std::size_t first = 2 + a_extra * LandscapeSeamsFix::TexturesPerExtra;
			if ((a_word | a_words[first] | a_words[first + 1]) >> kDescriptorBits)
				::RenderGraph::Fatal("landscape seams", "a descriptor index does not fit the shading row's bits");
			a_words[first] |= (a_word & ((1u << kHeightBits) - 1u)) << kDescriptorBits;
			a_words[first + 1] |= (a_word >> kHeightBits) << kDescriptorBits;
		}

		// False when the slot is not a land quad, which drops it from the candidates.
		bool CaptureSlot(Api::ShadingFieldCapture& a_capture, std::uint32_t a_slot, bool a_forced)
		{
			auto& textures = GpuTextures::Get();
			auto* geometry = a_slot < a_capture.objectGeometry.size() ? a_capture.objectGeometry[a_slot] : nullptr;
			auto* property = geometry ? geometry->GetGeometryRuntimeData().shaderProperty.get() : nullptr;
			const bool land = property && property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kMultiTextureLandscape);
			auto source = land ? LandscapeSeamsFix::GetInstance().CaptureResources(geometry) : nullptr;
			if (!source) {
				if (const auto it = captured.find(a_slot); it != captured.end()) {
					ReleaseRow(it->second.row);
					drawnMoved |= it->second.complete;
					captured.erase(it);
					a_capture.Put(a_slot, {});
				}
				return land;
			}
			auto [entry, inserted] = captured.try_emplace(a_slot);
			auto& previous = entry->second;
			const auto [views, loading] = ViewsOf(*source);
			previous.wanted = views;
			const bool sameGeometry = previous.geometry == geometry;
			previous.geometry = geometry;
			bool invalid = false, superseded = false;
			for (std::size_t t = kFirstTexture; t < previous.bindings.size(); ++t) {
				const auto& binding = previous.bindings[t];
				invalid |= binding.index == GpuTextures::kInvalid || binding.pending;
				superseded |= GpuTextures::Superseded(binding.owner.get());
			}
			const bool sourceChanged = previous.source != source, viewsChanged = previous.views != views;
			const std::array why{ inserted, sourceChanged, viewsChanged, a_forced, invalid, superseded };
			if (!std::ranges::contains(why, true))
				return true;
			for (std::size_t r = 0; r < why.size(); ++r)
				reasons[r] += why[r] ? 1u : 0u;
			std::array<GpuTextures::Binding, kViews> bindings{};
			bool valid = true;
			// Never written after they are made, so the graph does not track them.
			for (std::size_t t = kFirstTexture; t < views.size(); ++t) {
				// The same view keeps its last binding while a new window is asked for. A new window captures the quad again.
				const GpuTextures::Binding held = previous.views[t] == views[t] ? previous.bindings[t] : GpuTextures::Binding{};
				if (!loading[t])
					bindings[t] = BindView(views[t], &held);
				valid &= bindings[t].index != GpuTextures::kInvalid;
			}
			// The last complete value still holds the old resources, so it is drawn until every texture of the new source is bound.
			if (!valid && previous.complete && sameGeometry && !inserted && (sourceChanged || viewsChanged)) {
				++heldSources;
				a_capture.Put(a_slot, previous.value, previous.sealed);
				return true;
			}
			if (sourceChanged || !previous.row) {
				const auto row = AcquireRow(source);
				if (!row) {
					waitingSlots.push_back(a_slot);
					if (previous.complete && sameGeometry) {
						a_capture.Put(a_slot, previous.value, previous.sealed);
						return true;
					}
					ReleaseRow(previous.row);
					drawnMoved |= previous.complete;
					previous = {};
					previous.geometry = geometry;
					previous.wanted = views;
					a_capture.Put(a_slot, {});
					return true;
				}
				ReleaseRow(previous.row);
				previous.row = *row;
			}
			std::array<std::uint32_t, LandscapeSeamsFix::NumPSTextures> indices{};
			std::vector<std::shared_ptr<const void>> owners;
			owners.reserve(views.size());
			indices[kDataSlot] = WordOf(previous.row);
			for (std::size_t t = kFirstTexture; t < views.size(); ++t) {
				previous.bindings[t] = std::move(bindings[t]);
				const auto& binding = previous.bindings[t];
				if (binding.index == GpuTextures::kInvalid)
					++invalidSlots[t];
				const std::uint32_t word = binding.index + 1;  // zero is an unpopulated row
				if (t < kHeightViews)
					indices[t] = word;
				else if (valid)
					PackHeights(indices, t - kHeightViews, word);
				owners.push_back(binding.owner);
			}
			previous.source = std::move(source);
			previous.views = views;
			std::array<float, Api::kShadingFieldValueFloats> value{};
			static_assert(sizeof(indices) == sizeof(value));
			if (valid)
				std::memcpy(value.data(), indices.data(), sizeof(indices));
			auto sealed = textures.Seal(owners);
			// Compared as bytes: the words are descriptors, not numbers.
			if (valid != previous.complete || (valid && std::memcmp(value.data(), previous.value.data(), sizeof(value)) != 0)) {
				previous.version = ++valueVersions;
				drawnMoved = true;
			}
			previous.complete = valid;
			if (valid) {
				previous.value = value;
				previous.sealed = sealed;
			} else
				previous.sealed.reset();
			a_capture.Put(a_slot, value, std::move(sealed));
			return true;
		}

		/** @brief Tells the terrain pages, which hold a drawn copy of the land, which seams are out of date. */
		void ReportDrawn()
		{
			if (!std::exchange(drawnMoved, false))
				return;
			static std::uint64_t serial = 0;
			auto drawn = std::make_shared<LandscapeSeamsDrawn>();
			drawn->serial = ++serial;
			drawn->quads.reserve(captured.size());
			for (const auto& [slot, quad] : captured) {
				if (!quad.complete || !quad.source)
					continue;
				constexpr float kQuadUnits = 2048.0f;
				const auto& origin = quad.source->quad.Origin;
				drawn->quads.push_back({ static_cast<std::int32_t>(std::lround(origin.x / kQuadUnits)), static_cast<std::int32_t>(std::lround(origin.y / kQuadUnits)), quad.version });
			}
			LandscapeSeamsFix::GetInstance().SetDrawn(std::move(drawn));
		}

		void CaptureSeams(Api::ShadingFieldCapture& a_capture)
		{
			DCLF_ZONE("CS.DCLF.Landscape.Seams");
			table.named.Begin(a_capture.sample, a_capture.settledSample, a_capture.rowRoom);
			const auto retry = std::exchange(waitingSlots, {});
			reasons = {};
			heldSources = 0;
			invalidSlots = {};
			const char* pass = "dirty";
			auto& textures = GpuTextures::Get();
			// Read before any quad, so a later change is seen at the next capture.
			const std::uint64_t changes = LandscapeSeamsFix::GetInstance().ResourceChanges();
			changedViews.clear();
			const bool relocationsComplete = textures.RelocatedViews(relocationCursor, changedViews);
			auto& bindings = Bindings();
			++bindings.captures;
			if (relocationsComplete) {
				for (auto* view : changedViews)
					if (const auto it = bindings.views.find(view); it != bindings.views.end())
						it->second.refused = false;
			} else
				for (auto& [view, binding] : bindings.views)
					binding.refused = false;
			DrainReplies(changedViews);
			std::sort(changedViews.begin(), changedViews.end());
			const bool loaded = bindings.loads.Drain([](MaterialWrites::TextureLoaded&&) {}) != 0;
			if (bindings.captures % 60 == 0)
				std::erase_if(bindings.views, [&](const auto& a_item) { return !a_item.second.asked && bindings.captures - a_item.second.used > kViewEvictAfter; });
			const bool seamsChanged = std::exchange(seamsChanges, changes) != changes;
			const bool full = !relocationsComplete || seamsChanged || loaded;
			if (full)
				pass = !relocationsComplete ? "full (relocations)" :
				       seamsChanged         ? "full (seams)" :
				                              "full (texture loaded)";
			const std::unordered_set<std::uint32_t> reset(a_capture.changedObjects.begin(), a_capture.changedObjects.end());
			candidates.insert(a_capture.changedObjects.begin(), a_capture.changedObjects.end());
			for (const auto slot : a_capture.freedObjects)
				if (candidates.erase(slot) && captured.contains(slot))
					CaptureSlot(a_capture, slot, false);
			if (full) {
				for (auto it = candidates.begin(); it != candidates.end();) {
					if (CaptureSlot(a_capture, *it, reset.contains(*it)))
						++it;
					else
						it = candidates.erase(it);
				}
			} else {
				dirty.assign(a_capture.changedObjects.begin(), a_capture.changedObjects.end());
				dirty.insert(dirty.end(), retry.begin(), retry.end());
				if (!changedViews.empty())
					for (const auto& [slot, previous] : captured)
						if (std::ranges::any_of(previous.wanted, [](auto* a_view) { return a_view && std::ranges::binary_search(changedViews, a_view); }))
							dirty.push_back(slot);
				std::sort(dirty.begin(), dirty.end());
				dirty.erase(std::unique(dirty.begin(), dirty.end()), dirty.end());
				for (const auto slot : dirty)
					if (!CaptureSlot(a_capture, slot, reset.contains(slot)))
						candidates.erase(slot);
			}
			ReportDrawn();
			if (!TracyIsConnected)
				return;
			char text[320];
			[[maybe_unused]] const auto written = fmt::format_to_n(text, sizeof(text),
				"{}: quads {} dirty {} changed {}; recaptured new {} source {} views {} forced {} invalid {} superseded {}; held {}; invalid by slot {}",
				pass, candidates.size(), full ? 0 : dirty.size(), a_capture.changedObjects.size(), reasons[0], reasons[1], reasons[2], reasons[3], reasons[4], reasons[5],
				heldSources, fmt::join(invalidSlots, "/"));
			ZoneText(text, std::min<std::size_t>(written.size, sizeof(text)));
		}

		Api::FrameRowSetId quadPool;  // install

		struct QuadTableInput
		{
			std::vector<std::pair<std::uint32_t, std::shared_ptr<const LandscapeSeamsFix::Resources>>> rows;
			std::uint32_t count = 0;  // blocks
		};
		std::shared_ptr<const QuadTableInput> idleTable;

		// The producers run one at a time, in frame order.
		KeptWholeArray<SeamBlock> producedQuads;

		// The rows wanted, posted to the revisions on the render thread.
		std::atomic<std::uint32_t> rowDemand{ Api::NamedRows::kFirstDemand };

		// Game half, after this frame's capture.
		Api::FrameValueInput KickQuads(const Api::FrameRowSetKick&)
		{
			const auto count = WordOf(static_cast<std::uint32_t>(table.rows.size() - 1)) + 1;
			rowDemand.store(table.named.Demand(), std::memory_order_release);
			if (!table.unsent.empty())
				return { std::make_shared<const QuadTableInput>(QuadTableInput{ std::exchange(table.unsent, {}), count }) };
			if (!idleTable || idleTable->count != count)
				idleTable = std::make_shared<const QuadTableInput>(QuadTableInput{ {}, count });
			return { idleTable };
		}

		void SampleQuads(Api::FrameRowSetProducer& a_producer)
		{
			a_producer.BeginBuild(producedQuads);
			auto& rows = producedQuads.Mutable();
			const auto* input = a_producer.Input<QuadTableInput>();
			const std::uint32_t count = input ? input->count : 0u;
			if (rows.size() < count) {
				const std::size_t first = rows.size();
				rows.resize(count, SeamBlock{});
				producedQuads.MarkRange(first, count - first);
			}
			if (input)
				for (const auto& [row, source] : input->rows) {
					const std::uint32_t first = FirstBlockOf(row);
					std::memcpy(&rows[first], &source->quad, sizeof(QuadData));
					std::memcpy(&rows[first + kDataBlocks], source->weights.data(), sizeof(source->weights));
					producedQuads.MarkRange(first, kQuadBlocks);
				}
		}

		void SendQuads(Api::FrameRowSetProducer& a_producer) { a_producer.Send(producedQuads); }
	}

	void InstallSeams(Api::InstallContext& a_context)
	{
		quadPool = a_context.RegisterFrameRowSet(
			{ .name = "landscape-seam-quads", .stride = sizeof(SeamBlock), .kick = &KickQuads, .sample = &SampleQuads, .send = &SendQuads, .require = [](const Api::FrameRowSetRequirements& a_requirements) -> std::uint64_t { return WordOf(std::max(a_requirements.posted, 1u) - 1) + 1; }, .postRows = [] { return rowDemand.load(std::memory_order_acquire); }, .textureRegister = kSeamQuadsRegister });
		a_context.RegisterShadingField(
			{ .name = "landscape seams", .field = Api::ShadingRowField::LandscapeSeams, .capture = &CaptureSeams, .rowsOf = quadPool });
	}
}
