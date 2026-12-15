// Landscape seam resources are per quad, captured into the object shading row without splitting terrain batches.
// The row holds the weights' and borrowed textures' descriptors, and slot 1 names the quad's row of a quad table, a frame-value
// pool read at t39. Row 0 is all zero, so its valid flag is off.
#include "EngineFixes/LandscapeSeamsFix.h"
#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"
#include "Features/DrawcallLimitFix/Core/Extensions/FrameBindings.h"
#include "Features/DrawcallLimitFix/Core/Extensions/FrameRowSets.h"
#include "Features/DrawcallLimitFix/Core/Extensions/ShadingFields.h"
#include "Features/DrawcallLimitFix/Core/Gpu/FrameValues.h"
#include "Features/DrawcallLimitFix/Core/Gpu/GpuTextures.h"
#include "Features/DrawcallLimitFix/Core/Runtime/KeptState.h"
#include "Features/DrawcallLimitFix/Core/Shading/MaterialPort.h"
#include "Features/DrawcallLimitFix/Core/Shading/MaterialWrites.h"
#include "Features/DrawcallLimitFix/Features/Landscape/Landscape.h"

#include <algorithm>
#include <array>
#include <fmt/ranges.h>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace DCLF::Features::Landscape
{
	namespace
	{
		struct Captured
		{
			std::shared_ptr<const LandscapeSeamsFix::Resources> source;
			std::array<GpuTextures::Binding, LandscapeSeamsFix::NumPSTextures> bindings;
			std::array<ID3D11ShaderResourceView*, LandscapeSeamsFix::NumPSTextures> views{};
			std::array<ID3D11ShaderResourceView*, LandscapeSeamsFix::NumPSTextures> wanted{};  // the last capture's: views, or what a waiting quad waits for
			const RE::BSGeometry* geometry = nullptr;
			std::uint32_t row = 0;  // the quad table's row, 0 for none
			// The last value put, while every texture was bound. A rebuilt quad (a neighbour's land loaded) keeps drawing it until
			// the new resources' textures are bound, so the quad keeps its seams meanwhile.
			std::array<float, Api::kShadingFieldValueFloats> value{};
			std::shared_ptr<const void> sealed;
			bool complete = false;
			bool waiting = false;  // a new source's textures are asked for and the last complete value is drawn
		};
		// The quad data's slot in the shading row. It names a quad table row, not a descriptor.
		constexpr std::size_t kDataSlot = 1;
		using QuadData = LandscapeSeamsFix::QuadData;

		struct QuadRow
		{
			std::shared_ptr<const LandscapeSeamsFix::Resources> source;  // held so its address, the row's key, is not reused
			std::uint32_t users = 0;
		};

		// The quad table. Render thread only. It never shrinks, so a stale row index still reads inside it.
		struct QuadTable
		{
			std::vector<QuadRow> rows = std::vector<QuadRow>(1);
			std::vector<std::uint32_t> freeRows;
			std::unordered_map<const LandscapeSeamsFix::Resources*, std::uint32_t> rowOf;
			// Rows no kick handed over yet.
			std::vector<std::pair<std::uint32_t, LandscapeSeamsFix::QuadData>> unsent;
		};
		QuadTable table;

		std::uint32_t AcquireRow(const std::shared_ptr<const LandscapeSeamsFix::Resources>& a_source)
		{
			if (const auto it = table.rowOf.find(a_source.get()); it != table.rowOf.end()) {
				++table.rows[it->second].users;
				return it->second;
			}
			std::uint32_t row;
			if (!table.freeRows.empty()) {
				row = table.freeRows.back();
				table.freeRows.pop_back();
			} else {
				row = static_cast<std::uint32_t>(table.rows.size());
				table.rows.emplace_back();
			}
			table.rows[row] = { a_source, 1 };
			table.rowOf.emplace(a_source.get(), row);
			table.unsent.emplace_back(row, a_source->quad);
			return row;
		}

		// No slot names a released row, so its stale bytes are never read. Frames already recorded keep their own table version.
		void ReleaseRow(std::uint32_t a_row)
		{
			if (!a_row || --table.rows[a_row].users)
				return;
			table.rowOf.erase(table.rows[a_row].source.get());
			table.rows[a_row].source.reset();
			table.freeRows.push_back(a_row);
		}
		using Views = std::array<ID3D11ShaderResourceView*, LandscapeSeamsFix::NumPSTextures>;
		std::unordered_set<std::uint32_t> candidates;
		std::unordered_map<std::uint32_t, Captured> captured;
		std::uint32_t generation = ~0u;
		// While neither moves, a captured quad can only change through its slot's object, or a texture view that moved, loaded or was answered.
		std::uint64_t seamsChanges = ~0ull;
		std::uint64_t relocationCursor = 0;
		std::vector<ID3D11ShaderResourceView*> changedViews;  // moved, or their binding answered, since the last capture
		std::vector<std::uint32_t> dirty;  // Slots to capture again this frame.
		// Why this frame's captures recaptured, for the zone's text: new, device, source, views, forced, invalid, superseded.
		std::array<std::uint32_t, 7> reasons{};
		// This frame's quads that drew their last complete value while a new source's textures were asked for.
		std::uint32_t heldSources = 0;
		// This frame's invalid bindings (asked for, or failed) by texture slot.
		std::array<std::uint32_t, LandscapeSeamsFix::NumPSTextures> invalidSlots{};

		/**
		 * @brief The seam textures' bindings. An import can take milliseconds, so the capture never imports: it asks the import lane
		 * (GpuTextures::Request) and a quad stays without its seams (its row's valid flag off) until every texture is bound, as a quad
		 * whose texture is still streaming in does. The view is held so its address, the key, is not reused while cached.
		 */
		struct ViewBinding
		{
			winrt::com_ptr<ID3D11ShaderResourceView> view;
			GpuTextures::Binding binding;  // kInvalid until the first reply
			bool asked = false;
			bool refused = false;  // the import failed: asked again only once the view moved
			std::uint32_t used = 0;  // the capture that last used it
		};
		constexpr std::uint32_t kViewEvictAfter = 300;  // captures a view may go unused before its binding is dropped
		struct ViewBindings
		{
			GpuTextures::Replies replies;
			MaterialWrites::TextureLoads loads;  // ViewsOf's watched textures
			std::uint64_t cookie = 1;  // a device change asks again under a new one
			std::uint32_t captures = 0;
			std::unordered_map<ID3D11ShaderResourceView*, ViewBinding> views;
		};
		ViewBindings& Bindings()
		{
			static auto* bindings = new ViewBindings;  // the import lane may answer while the process ends
			return *bindings;
		}

		/**
		 * @brief Takes the import lane's answers and lists their views in a_answered, whose quads are captured again. A failed import leaves
		 * the binding invalid, and the quad draws without seams.
		 */
		void DrainReplies(std::vector<ID3D11ShaderResourceView*>& a_answered)
		{
			auto& state = Bindings();
			state.replies.Drain([&](GpuTextures::Reply&& a_reply) {
				if (a_reply.cookie != state.cookie)
					return;
				const auto it = state.views.find(a_reply.view);
				if (it == state.views.end())
					return;
				it->second.asked = false;
				it->second.refused = !a_reply.binding.owner;
				if (it->second.refused)
					return;
				a_answered.push_back(a_reply.view);
				// Moved meanwhile: the capture asks again.
				if (GpuTextures::Superseded(a_reply.binding.owner.get()))
					return;
				it->second.binding = std::move(a_reply.binding);
			});
		}

		/**
		 * @brief a_view's binding. While it is asked for, a_held (the quad's last binding of this view) is kept and marked pending, as a
		 * material holds its old window: a superseded window still reads the same texture at its old detail. With nothing to hold,
		 * the binding is invalid. Null views read zero.
		 */
		GpuTextures::Binding BindView(ID3D11ShaderResourceView* a_view, const GpuTextures::Binding* a_held)
		{
			auto& textures = GpuTextures::Get();
			if (!a_view)
				return textures.NullBinding();
			auto& state = Bindings();
			auto [it, inserted] = state.views.try_emplace(a_view);
			auto& entry = it->second;
			if (inserted)
				entry.view.copy_from(a_view);
			entry.used = state.captures;
			const bool bound = entry.binding.index != GpuTextures::kInvalid && !GpuTextures::Superseded(entry.binding.owner.get());
			if (!bound && !entry.asked && !entry.refused) {
				entry.binding = {};
				textures.Request(a_view, GpuTextures::Tag(GpuTextures::Source::FrameSlot, LandscapeSeamsFix::FirstPSTexture), state.replies, state.cookie);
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

		/** @brief The views a_source's quad draws with. A texture the engine has not loaded yet is watched, and its load captures the quads again. */
		Views ViewsOf(const LandscapeSeamsFix::Resources& a_source)
		{
			Views views{};
			views[0] = a_source.weights.get();
			// kDataSlot stays null: the quad table holds the data.
			for (std::size_t extra = 0; extra < a_source.extras.size(); ++extra)
				for (std::size_t t = 0; t < a_source.extras[extra].size(); ++t)
					if (const auto& texture = a_source.extras[extra][t]) {
						auto& view = views[2 + extra * LandscapeSeamsFix::TexturesPerExtra + t];
						view = MaterialPort::ViewOf(texture.get());
						if (!view) {
							MaterialWrites::WatchTextureLoad(texture.get(), Bindings().loads);
							view = MaterialPort::ViewOf(texture.get());
						}
					}
			return views;
		}

		// Returns false when the slot is not a land quad, which drops it from the candidates.
		bool CaptureSlot(Api::ShadingFieldCapture& a_capture, std::uint32_t a_slot, bool a_changedDevice, bool a_forced)
		{
			auto& textures = GpuTextures::Get();
			auto* geometry = a_slot < a_capture.objectGeometry.size() ? a_capture.objectGeometry[a_slot] : nullptr;
			auto* property = geometry ? geometry->GetGeometryRuntimeData().shaderProperty.get() : nullptr;
			const bool land = property && property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kMultiTextureLandscape);
			auto source = land ? LandscapeSeamsFix::GetInstance().CaptureResources(geometry) : nullptr;
			if (!source) {
				if (const auto it = captured.find(a_slot); it != captured.end()) {
					ReleaseRow(it->second.row);
					captured.erase(it);
					a_capture.Put(a_slot, {});
				}
				return land;
			}
			auto [entry, inserted] = captured.try_emplace(a_slot);
			auto& previous = entry->second;
			const Views views = ViewsOf(*source);
			previous.wanted = views;
			const bool sameGeometry = previous.geometry == geometry;
			previous.geometry = geometry;
			bool invalid = false, superseded = false;
			for (std::size_t t = 0; t < previous.bindings.size(); ++t) {
				if (t == kDataSlot)
					continue;
				const auto& binding = previous.bindings[t];
				// Null descriptors have device owners, not imports that Superseded can inspect.
				invalid |= binding.index == GpuTextures::kInvalid || binding.pending;
				superseded |= previous.views[t] && GpuTextures::Superseded(binding.owner.get());
			}
			const bool sourceChanged = previous.source != source, viewsChanged = previous.views != views;
			const bool changed = inserted || a_changedDevice || sourceChanged || viewsChanged || a_forced || invalid || superseded;
			if (changed) {
				std::size_t r = 0;
				for (const bool why : { inserted, a_changedDevice, sourceChanged, viewsChanged, a_forced, invalid, superseded })
					reasons[r++] += why ? 1u : 0u;
			}
			if (!changed)
				return true;
			std::array<GpuTextures::Binding, LandscapeSeamsFix::NumPSTextures> bindings{};
			bool valid = views[0] != nullptr;
			// These are IMMUTABLE D3D11 resources or file textures, exempt from graph tracking, so one import per view is enough.
			for (std::size_t t = 0; t < views.size(); ++t) {
				if (t == kDataSlot)
					continue;
				// The land's textures stream. The binding follows the window there is now; a new window supersedes it, which the
				// relocation log names, and the quad is captured again then.
				// The same view keeps its last binding while a new one is asked for.
				const GpuTextures::Binding held = previous.views[t] == views[t] ? previous.bindings[t] : GpuTextures::Binding{};
				bindings[t] = BindView(views[t], &held);
				valid &= bindings[t].index != GpuTextures::kInvalid;
			}
			// A rebuild gives the quad new resources, whose weights are a new view with nothing to hold. Until every texture of the
			// new source is bound, the quad keeps its last complete value, which still holds the old resources.
			if (!valid && previous.complete && sameGeometry && !inserted && !a_changedDevice && (sourceChanged || viewsChanged)) {
				previous.waiting = true;
				++heldSources;
				a_capture.Put(a_slot, previous.value, previous.sealed);
				return true;
			}
			std::array<std::uint32_t, LandscapeSeamsFix::NumPSTextures> indices{};
			std::vector<std::shared_ptr<const void>> owners;
			owners.reserve(views.size());
			if (sourceChanged || !previous.row) {
				const std::uint32_t row = AcquireRow(source);
				ReleaseRow(previous.row);
				previous.row = row;
			}
			for (std::size_t t = 0; t < views.size(); ++t) {
				if (t == kDataSlot) {
					indices[t] = previous.row;
					continue;
				}
				previous.bindings[t] = std::move(bindings[t]);
				const auto& binding = previous.bindings[t];
				if (binding.index == GpuTextures::kInvalid)
					++invalidSlots[t];
				indices[t] = binding.index + 1;  // Zero is an unpopulated row; descriptor zero is still usable.
				owners.push_back(binding.owner);
			}
			previous.source = std::move(source);
			previous.views = views;
			std::array<float, Api::kShadingFieldValueFloats> value{};
			static_assert(sizeof(indices) == sizeof(value));
			if (valid)
				std::memcpy(value.data(), indices.data(), sizeof(indices));
			auto sealed = textures.Seal(owners);
			previous.complete = valid;
			previous.waiting = false;
			if (valid) {
				previous.value = value;
				previous.sealed = sealed;
			} else
				previous.sealed.reset();
			a_capture.Put(a_slot, value, std::move(sealed));
			return true;
		}

		void CaptureSeams(Api::ShadingFieldCapture& a_capture)
		{
			DCLF_ZONE("CS.DCLF.Landscape.Seams");
			reasons = {};
			heldSources = 0;
			invalidSlots = {};
			// The zone's text: the pass, the quads it captured again and why. Called where the capture ends.
			const char* pass = "dirty";
			std::size_t dirtyCount = 0;
			const auto report = [&] {
				if (!TracyIsConnected)
					return;
				char text[320];
				[[maybe_unused]] const auto written = fmt::format_to_n(text, sizeof(text),
					"{}: quads {} dirty {} changed {}; recaptured new {} device {} source {} views {} forced {} invalid {} superseded {}; held {}; invalid by slot {}",
					pass, candidates.size(), dirtyCount, a_capture.changedObjects.size(), reasons[0], reasons[1], reasons[2], reasons[3], reasons[4], reasons[5], reasons[6],
					heldSources, fmt::join(invalidSlots, "/"));
				ZoneText(text, std::min<std::size_t>(written.size, sizeof(text)));
			};
			auto& textures = GpuTextures::Get();
			// Read before any quad, so a later change is seen at the next capture.
			const std::uint64_t changes = LandscapeSeamsFix::GetInstance().ResourceChanges();
			changedViews.clear();
			const bool relocationsComplete = textures.RelocatedViews(relocationCursor, changedViews);
			const bool changedDevice = generation != textures.Generation();
			generation = textures.Generation();
			auto& bindings = Bindings();
			++bindings.captures;
			if (changedDevice) {
				bindings.views.clear();
				++bindings.cookie;
			}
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
			const bool full = changedDevice || !relocationsComplete || seamsChanged || loaded;
			if (full)
				pass = changedDevice ? "full (device)" : !relocationsComplete ? "full (relocations)" : seamsChanged ? "full (seams)" : "full (texture loaded)";
			const std::unordered_set<std::uint32_t> reset(a_capture.changedObjects.begin(), a_capture.changedObjects.end());
			for (const auto slot : a_capture.changedObjects)
				candidates.insert(slot);
			for (const auto slot : a_capture.freedObjects)
				if (candidates.erase(slot) && captured.contains(slot))
					CaptureSlot(a_capture, slot, false, false);
			if (full) {
				for (auto it = candidates.begin(); it != candidates.end();) {
					if (CaptureSlot(a_capture, *it, changedDevice, reset.contains(*it)))
						++it;
					else
						it = candidates.erase(it);
				}
				report();
				return;
			}
			// With no seams fix change, a quad without resources stays that way. Recapture changed slots and the quads of changed views.
			dirty.assign(a_capture.changedObjects.begin(), a_capture.changedObjects.end());
			if (!changedViews.empty())
				for (const auto& [slot, previous] : captured)
					if (std::ranges::any_of(previous.wanted, [](auto* a_view) { return a_view && std::ranges::binary_search(changedViews, a_view); }))
						dirty.push_back(slot);
			std::sort(dirty.begin(), dirty.end());
			dirty.erase(std::unique(dirty.begin(), dirty.end()), dirty.end());
			dirtyCount = dirty.size();
			for (const auto slot : dirty)
				if (!CaptureSlot(a_capture, slot, false, reset.contains(slot)))
					candidates.erase(slot);
			report();
		}
	}

	namespace
	{
		Api::FrameRowSetId quadPool;  // install

		struct QuadTableInput
		{
			std::vector<std::pair<std::uint32_t, QuadData>> rows;
			std::uint32_t count = 0;
		};
		std::shared_ptr<const QuadTableInput> idleTable;

		// The producers run one at a time in frame order.
		KeptWholeArray<QuadData> producedQuads;

		// Game half, at the sampling kick, after this frame's capture: every row made since the last kick.
		// Game half: the quad rows made so far, posted to the revisions on the render thread. The table only grows.
		std::atomic<std::uint32_t> quadRows{ 0 };

		Api::FrameValueInput KickQuads(const Api::FrameRowSetKick&)
		{
			const auto count = static_cast<std::uint32_t>(table.rows.size());
			quadRows.store(count, std::memory_order_release);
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
				rows.resize(count, QuadData{});
				producedQuads.MarkRange(first, count - first);
			}
			if (input)
				for (const auto& [at, row] : input->rows) {
					if (at >= rows.size())
						continue;
					rows[at] = row;
					producedQuads.Mark(at);
				}
		}

		void SendQuads(Api::FrameRowSetProducer& a_producer)
		{
			a_producer.Send(producedQuads);
		}

		void SelectQuadTable(Api::FrameBindingSelect& a_select)
		{
			if (a_select.renderThread)
				a_select.index = FrameValues::Get().RowSetIndex(quadPool);
		}
	}

	void InstallSeams(Api::InstallContext& a_context)
	{
		quadPool = a_context.RegisterFrameRowSet(
			{ .name = "landscape-seam-quads", .stride = sizeof(QuadData), .kick = &KickQuads, .sample = &SampleQuads, .send = &SendQuads,
				.require = [](const Api::FrameRowSetRequirements& a_requirements) -> std::uint64_t { return a_requirements.posted; },
				.postRows = [] { return quadRows.load(std::memory_order_acquire); } });
		a_context.RegisterFrameBinding({ .name = "landscape seam quads SRV", .textureRegister = kSeamQuadsRegister, .select = &SelectQuadTable });
		// Word kDataSlot names the quad row.
		a_context.RegisterShadingField(
			{ .name = "landscape seams", .field = Api::ShadingRowField::LandscapeSeams, .capture = &CaptureSeams, .rowsOf = quadPool, .rowWord = static_cast<std::uint32_t>(kDataSlot) });
	}
}
