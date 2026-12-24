// The diagnostic capture's water shapes. See WaterShapes.h.

#include "Features/DrawcallLimitFix/Features/Water/Diagnostics/WaterShapes.h"

#include "Features/DrawcallLimitFix/Diagnostics/Draws/DrawsState.h"
#include "Features/DrawcallLimitFix/Diagnostics/Draws/DrawsView.h"
#include "Features/DrawcallLimitFix/Features/Lod/LodGateTrace.h"
#include "RenderGraph/HostCopy.h"
#include "SceneRenderer/Api/CoordinatorComponents.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string_view>
#include <unordered_map>

namespace DCLF::Features::Water::Shapes
{
	namespace
	{
		constexpr std::size_t kMaxShapes = 1u << 16;
		// Not-drawn shapes listed by name in shapes.txt, nearest first: of the distant water, and of the rest.
		constexpr std::size_t kListedDistant = 30, kListedOther = 10;

		constexpr std::array<const char*, static_cast<std::size_t>(Placement::Count)> kPlacementNames{ "LOD tile", "LOD", "procedural", "cell or static" };

		// BuildDrawsCS's visibility word: the verdict in bits 0-1, colour drawn in bit 3, the stamp above bit 4.
		constexpr std::uint32_t kVerdictMask = 3, kColourDrawn = 8, kStampShift = 4, kStampMask = 0x0FFFFFFFu;
		// A deferred range object's verdicts (BuildDrawsCS's kDeferred*).
		constexpr std::uint32_t kDeferredOccluded = 0, kDeferredVisible = 1, kDeferredFrustum = 2, kDeferredUndrawable = 3;
		constexpr std::uint32_t kNoSlot = ~0u;

		struct Record
		{
			std::string name, parent, reference, chain, hidden;
			Sample last;  // its name pointers cleared
			std::uint64_t lastWalk = 0;
			std::uint32_t walks = 0, hiddenWalks = 0, heldWalks = 0, gatedWalks = 0;
		};

		struct State
		{
			std::mutex mutex;
			std::unordered_map<const void*, Record> shapes;
			std::uint64_t walks = 0, dropped = 0;
		};

		State& Get()
		{
			static State state;
			return state;
		}

		void Assign(std::string& a_to, const char* a_from)
		{
			const std::string_view from = a_from ? a_from : "";
			if (a_to != from)
				a_to = from;
		}

		/** @brief The terrain LOD level in a block's name (<worldspace>.<level>.<x>.<y>), 0 without one. */
		std::uint32_t LevelIn(std::string_view a_text)
		{
			const auto number = [&](std::size_t& a_at, bool a_signed) -> std::optional<long> {
				const std::size_t start = a_at;
				if (a_signed && a_at < a_text.size() && a_text[a_at] == '-')
					++a_at;
				const std::size_t digits = a_at;
				while (a_at < a_text.size() && std::isdigit(static_cast<unsigned char>(a_text[a_at])))
					++a_at;
				if (a_at == digits) {
					a_at = start;
					return std::nullopt;
				}
				return std::strtol(std::string(a_text.substr(start, a_at - start)).c_str(), nullptr, 10);
			};
			for (std::size_t dot = a_text.find('.'); dot != std::string_view::npos; dot = a_text.find('.', dot + 1)) {
				std::size_t at = dot + 1;
				const auto level = number(at, false);
				if (!level || at >= a_text.size() || a_text[at] != '.')
					continue;
				++at;
				if (!number(at, true) || at >= a_text.size() || a_text[at] != '.')
					continue;
				++at;
				if (!number(at, true))
					continue;
				if (*level == 4 || *level == 8 || *level == 16 || *level == 32)
					return static_cast<std::uint32_t>(*level);
			}
			return 0;
		}

		/** @brief BuildDrawsCS's Culled with the colour latch: the planes, then the bound's corners against the view's clip volume. */
		bool FrustumCulled(const ::SceneRenderer::Draws::BuildDrawsLatch& a_latch, const float a_bound[4])
		{
			const float radius = a_bound[3], margin = a_latch.cullEye[3];
			for (std::uint32_t p = 0; p < 6; ++p) {
				const auto& plane = a_latch.cullPlanes[p];
				if ((a_latch.cullPlaneMask & (1u << p)) && plane[0] * a_bound[0] + plane[1] * a_bound[1] + plane[2] * a_bound[2] - plane[3] < -(radius + margin))
					return true;
			}
			const float centre[3] = { a_bound[0] - a_latch.cullEye[0], a_bound[1] - a_latch.cullEye[1], a_bound[2] - a_latch.cullEye[2] };
			const bool noNearPlane = (a_latch.cullFlags & 0x200u) != 0;
			std::array<bool, 4> sides{ true, true, true, true };
			std::array<bool, 2> depths{ true, true };
			const auto& m = a_latch.viewProj;
			for (std::uint32_t corner = 0; corner < 8; ++corner) {
				const float v[4] = { centre[0] + ((corner & 1) ? radius : -radius), centre[1] + ((corner & 2) ? radius : -radius),
					centre[2] + ((corner & 4) ? radius : -radius), 1.0f };
				float clip[4];
				for (std::uint32_t row = 0; row < 4; ++row)
					clip[row] = m[row * 4 + 0] * v[0] + m[row * 4 + 1] * v[1] + m[row * 4 + 2] * v[2] + m[row * 4 + 3] * v[3];
				sides[0] = sides[0] && clip[0] < -clip[3];
				sides[1] = sides[1] && clip[0] > clip[3];
				sides[2] = sides[2] && clip[1] < -clip[3];
				sides[3] = sides[3] && clip[1] > clip[3];
				depths[0] = depths[0] && clip[2] < 0.0f && !noNearPlane;
				depths[1] = depths[1] && clip[2] > clip[3];
			}
			return std::ranges::any_of(sides, std::identity{}) || std::ranges::any_of(depths, std::identity{});
		}

		/** @brief What the window's end found of one shape. */
		struct Row
		{
			const void* geometry = nullptr;
			const Record* record = nullptr;
			bool present = false;
			std::uint32_t level = 0;
			bool haveBound = false, inView = false;
			std::array<float, 4> bound{};
			float distance = -1.0f;
			std::string gpu = "-";
			std::string outcome, detail;
			bool drawn = false;
		};

		/** @brief The GPU's side, read once at the window's end. */
		struct Gpu
		{
			std::string note;  // why there are no words, empty when there are
			std::shared_ptr<::RenderGraph::HostCopy> copy;
			std::vector<std::uint32_t> words;
			::SceneRenderer::Draws::BuildDrawsLatch latch{};
			bool haveLatch = false;
			org::async::KeptElements<BindlessPlacement> rows;
		};

		/** @brief Submits the copy of the visibility words, and takes the CPU's side of the same frame. */
		Gpu StartGpu(std::uint32_t a_maxSlot)
		{
			Gpu out;
			const auto* draws = ::DCLF::Diagnostics::DrawsView::Find();
			if (!draws || !draws->resources || !draws->resources->visibility) {
				out.note = "skipped: DCLF's draws are not made";
				return out;
			}
			if (!RenderGraphRuntime::Get().Host()) {
				out.note = "skipped: no render graph";
				return out;
			}
			if (const char* why = ::RenderGraph::HostCopy::Unavailable()) {
				out.note = fmt::format("skipped: {}", why);
				return out;
			}
			try {
				const auto buffer = ::SceneRenderer::Draws::Target(draws->resources->visibility);
				if (!buffer) {
					out.note = "skipped: no visibility buffer";
					return out;
				}
				const std::uint64_t bytes = std::min<std::uint64_t>(buffer->GetSize(), (std::uint64_t(a_maxSlot) + 1) * 4);
				out.copy = ::RenderGraph::HostCopy::Submit("cs.dclf.water-shapes", { { buffer, 0, bytes } });
			} catch (const std::exception& e) {
				out.note = fmt::format("failed: {}", e.what());
			}
			out.latch = ::DCLF::Diagnostics::DrawsState::Get().sunUpload;
			out.haveLatch = out.latch.visibilityStamp != 0;
			out.rows = FrameValues::Get().SharedRowsIfDone();
			return out;
		}

		// Between End and Files. Render thread.
		struct Ended
		{
			std::string gates;
			Gpu gpu;
		};
		std::optional<Ended> ended;

		std::string GateText(std::uint64_t a_token)
		{
			const auto view = Lod::Gates::Trace::View(a_token);
			if (!view.known)
				return fmt::format("LOD gate {} (not seen in the window)", a_token);
			if (view.open)
				return fmt::format("LOD gate {}, open for {:.0f} ms with {} incoming geometries not ready{}", a_token, view.ageMs, view.pending,
					view.unmirrored ? fmt::format(" and {} roots the mirror has no record of", view.unmirrored) : std::string());
			if (view.flipped && !view.retired)
				return fmt::format("LOD gate {}, flipped after {:.0f} ms, waiting for its release", a_token, view.ageMs);
			return fmt::format("LOD gate {}, {} after {:.0f} ms", a_token, view.forced ? "forced" : "retired", view.ageMs);
		}

		/** @brief Fills a_row's outcome: the first reason, in the order the frame meets them, that the shape is not drawn. */
		void Judge(Row& a_row, const Gpu& a_gpu)
		{
			const auto& record = *a_row.record;
			const auto& s = record.last;
			const auto set = [&](const char* a_outcome, std::string a_detail) {
				a_row.outcome = a_outcome;
				a_row.detail = std::move(a_detail);
			};
			if (!a_row.present)
				return set("left", "left DCLF's scene during the window");
			if (!record.hidden.empty()) {
				const std::string where = s.hiddenDepth == 0 ? "the shape itself" : fmt::format("'{}', {} levels up,", record.hidden, s.hiddenDepth);
				if (s.gate && s.gateIncoming)
					return set("hidden by a LOD gate", fmt::format("{} is app-culled: {} holds the block it came with", where, GateText(s.gate)));
				return set("hidden", fmt::format("{} is app-culled, so the engine shows none of it{}", where,
										 s.gate ? fmt::format(" ({}, outgoing side)", GateText(s.gate)) : std::string()));
			}
			if (s.veto == Api::kVetoHold)
				return set("held out", s.gate ? fmt::format("held out of DCLF's set by {}", GateText(s.gate)) : std::string("held out of DCLF's set"));
			if (std::strcmp(s.refusal, "plain") != 0)
				return set("engine (refused)", fmt::format("the water port refused it ({}), so the engine's water batches draw it", s.refusal));
			if (s.reason != 0)
				return set("engine (ineligible)",
					fmt::format("Core's verdict is {}, so the engine draws it", s.reason < kIneligibleNames.size() ? kIneligibleNames[s.reason] : "?"));
			if (s.leafWaiting || !s.classified)
				return set("unclassified", "not classified yet: the mirror has no record of it, or no pass took its verdict");
			const std::uint32_t slot = s.slot != kNoSlot ? s.slot : s.layerSlot;
			if (slot == kNoSlot)
				return set("no slot", "eligible, without an object slot");
			if (s.waitCause)
				return set("waiting", fmt::format("its slot waits for the commit (cause {}, reason {})", s.waitCause, s.waitWhy));
			if (!s.resident)
				return set("not resident", "its slot is not resident in the set");
			if (!a_gpu.note.empty() || slot >= a_gpu.words.size())
				return set("no GPU verdict", a_gpu.note.empty() ? "its slot is past the visibility words read" : a_gpu.note);
			const std::uint32_t word = a_gpu.words[slot];
			if (!a_gpu.haveLatch || (word >> kStampShift) != (a_gpu.latch.visibilityStamp & kStampMask)) {
				a_row.gpu = "stale";
				return set("not culled this frame", "the last colour segment wrote no verdict for its slot: it is not a draw input of DCLF's water ranges");
			}
			switch (word & kVerdictMask) {
			case kDeferredVisible:
				a_row.gpu = (word & kColourDrawn) ? "drawn" : "visible";
				a_row.drawn = true;
				return set("drawn", "DCLF's water ranges drew it. If it is missing on the screen, the mask or the surface lost it");
			case kDeferredFrustum:
				a_row.gpu = "frustum";
				if (a_row.haveBound && a_row.inView)
					return set("frustum (CPU disagrees)", "the GPU's frustum test culled it, but its bound is inside the colour latch's view on the CPU");
				return set("frustum", "outside the view");
			case kDeferredOccluded:
				a_row.gpu = "hzb";
				return set("hzb", "the HZB found it behind the depth of the frame before");
			default:
				a_row.gpu = "undrawable";
				return set("undrawable", "its draw input has no drawable key");
			}
		}

		std::string Quoted(std::string_view a_text)
		{
			std::string out = "\"";
			for (const char c : a_text) {
				if (c == '"')
					out += '"';
				out += c;
			}
			return out + '"';
		}

		bool Distant(Placement a_placement) { return a_placement == Placement::Lod || a_placement == Placement::Tile; }
	}

	void Begin()
	{
		auto& state = Get();
		{
			std::scoped_lock lock(state.mutex);
			state.shapes.clear();
			state.walks = 0;
			state.dropped = 0;
		}
		Lod::Gates::Trace::Begin();
		Detail::recording.store(true, std::memory_order_release);
	}

	void NoteWalk(std::vector<Sample>& a_samples)
	{
		if (!Active())
			return;
		auto& state = Get();
		std::scoped_lock lock(state.mutex);
		const std::uint64_t walk = ++state.walks;
		for (auto& sample : a_samples) {
			auto it = state.shapes.find(sample.geometry);
			if (it == state.shapes.end()) {
				if (state.shapes.size() >= kMaxShapes) {
					++state.dropped;
					continue;
				}
				it = state.shapes.try_emplace(sample.geometry).first;
			}
			auto& record = it->second;
			Assign(record.name, sample.name);
			Assign(record.parent, sample.parent);
			Assign(record.reference, sample.reference);
			Assign(record.hidden, sample.hidden);
			if (record.chain != sample.chain)
				record.chain = std::move(sample.chain);
			sample.name = sample.parent = sample.reference = sample.hidden = nullptr;
			sample.chain.clear();
			record.last = std::move(sample);
			record.lastWalk = walk;
			++record.walks;
			record.hiddenWalks += record.hidden.empty() ? 0u : 1u;
			record.heldWalks += record.last.veto == Api::kVetoHold ? 1u : 0u;
			record.gatedWalks += record.last.gate ? 1u : 0u;
		}
	}

	void Cancel()
	{
		if (Detail::recording.exchange(false, std::memory_order_acq_rel))
			(void)Lod::Gates::Trace::End();
		ended.reset();
	}

	void End()
	{
		auto& state = Get();
		ended.reset();
		if (!Detail::recording.exchange(false, std::memory_order_acq_rel))
			return;
		ended.emplace();
		ended->gates = Lod::Gates::Trace::End();
		std::uint32_t maxSlot = 0;
		bool anySlot = false;
		{
			// The scene lane may still finish a walk it started before the flag fell; it takes the lock, and the records are read under it.
			std::scoped_lock lock(state.mutex);
			for (const auto& [geometry, record] : state.shapes)
				for (const std::uint32_t slot : { record.last.slot, record.last.layerSlot })
					if (slot != kNoSlot && record.lastWalk == state.walks) {
						maxSlot = std::max(maxSlot, slot);
						anySlot = true;
					}
		}
		if (anySlot)
			ended->gpu = StartGpu(maxSlot);
		else
			ended->gpu.note = "skipped: no tracked water shape has a slot";
	}

	bool Read() { return !ended || !ended->gpu.copy || ended->gpu.copy->Done(); }

	std::vector<std::pair<std::string, std::string>> Files()
	{
		auto& state = Get();
		if (!ended)
			return {};
		const auto gates = std::move(ended->gates);
		auto gpu = std::move(ended->gpu);
		ended.reset();
		if (gpu.copy && gpu.copy->Done()) {
			const auto bytes = gpu.copy->Bytes(0);
			gpu.words.resize(bytes.size() / 4);
			std::memcpy(gpu.words.data(), bytes.data(), gpu.words.size() * 4);
		} else if (gpu.copy)
			gpu.note = "failed: the GPU's words did not come in time";
		std::unique_lock lock(state.mutex);
		const std::uint64_t walks = state.walks;

		std::vector<Row> rows;
		rows.reserve(state.shapes.size());
		for (const auto& [geometry, record] : state.shapes) {
			Row row;
			row.geometry = geometry;
			row.record = &record;
			row.present = record.lastWalk == walks;
			row.level = LevelIn(record.name);
			if (!row.level)
				row.level = LevelIn(record.chain);
			const std::uint32_t slot = record.last.slot != kNoSlot ? record.last.slot : record.last.layerSlot;
			if (gpu.rows && slot != kNoSlot && slot < gpu.rows->size()) {
				const auto& bound = (*gpu.rows)[slot].bound;
				if (bound[3] >= 0.0f && std::isfinite(bound[3]) && bound[3] < 1.0e30f) {
					row.haveBound = true;
					std::copy_n(bound, 4, row.bound.begin());
					if (gpu.haveLatch) {
						row.inView = !FrustumCulled(gpu.latch, bound);
						const float dx = bound[0] - gpu.latch.cullEye[0], dy = bound[1] - gpu.latch.cullEye[1], dz = bound[2] - gpu.latch.cullEye[2];
						row.distance = std::max(0.0f, std::sqrt(dx * dx + dy * dy + dz * dz) - bound[3]);
					}
				}
			}
			Judge(row, gpu);
			rows.push_back(std::move(row));
		}
		std::ranges::sort(rows, [](const Row& a_left, const Row& a_right) {
			const auto rank = [](const Row& a_row) { return Distant(a_row.record->last.placement) ? 0 : 1; };
			if (rank(a_left) != rank(a_right))
				return rank(a_left) < rank(a_right);
			if (a_left.record->last.placement != a_right.record->last.placement)
				return a_left.record->last.placement < a_right.record->last.placement;
			const float left = a_left.distance < 0.0f ? 1.0e30f : a_left.distance, right = a_right.distance < 0.0f ? 1.0e30f : a_right.distance;
			return left < right;
		});

		std::string csv =
			"geometry,name,placement,lod_level,distance,radius,centre_x,centre_y,centre_z,in_view_cpu,gpu,outcome,detail,refusal,verdict,slot,layer_slot,veto,"
			"wait_cause,wait_why,resident,classified,hidden,hidden_depth,lod_gate,lod_gate_side,walks,hidden_walks,held_walks,parent,reference,chain\n";
		// Outcome counts per placement.
		std::map<std::string, std::array<std::uint32_t, static_cast<std::size_t>(Placement::Count)>> counts;
		std::string listedDistant, listedOther;
		std::size_t distantListed = 0, otherListed = 0, distantShapes = 0;
		for (const auto& row : rows) {
			const auto& r = *row.record;
			const auto& s = r.last;
			const auto placement = static_cast<std::size_t>(s.placement);
			++counts[row.outcome][placement];
			distantShapes += Distant(s.placement) && row.present ? 1u : 0u;
			const auto number = [](float a_value, bool a_have) { return a_have ? fmt::format("{:.0f}", a_value) : std::string(); };
			csv += fmt::format("{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},", row.geometry, Quoted(r.name), kPlacementNames[placement], row.level ? std::to_string(row.level) : "",
				number(row.distance, row.distance >= 0.0f), number(row.bound[3], row.haveBound), number(row.bound[0], row.haveBound), number(row.bound[1], row.haveBound),
				number(row.bound[2], row.haveBound), row.haveBound && gpu.haveLatch ? (row.inView ? "1" : "0") : "", row.gpu, row.outcome, Quoted(row.detail), s.refusal,
				s.reason < kIneligibleNames.size() ? kIneligibleNames[s.reason] : "?");
			const auto slotText = [](std::uint32_t a_slot) { return a_slot == kNoSlot ? std::string() : std::to_string(a_slot); };
			csv += fmt::format("{},{},{},{},{},{:d},{:d},{},{},{},{},{},{},{},{},{},{}\n", slotText(s.slot), slotText(s.layerSlot),
				s.veto == Api::kVetoHold ? "hold" : s.veto == Api::kVetoObserve ? "observe" :
																				  "",
				s.waitCause, s.waitWhy, s.resident, s.classified, Quoted(r.hidden),
				r.hidden.empty() ? std::string() : std::to_string(s.hiddenDepth), s.gate ? std::to_string(s.gate) : std::string(),
				s.gate ? (s.gateIncoming ? "incoming" : "outgoing") : "", r.walks, r.hiddenWalks, r.heldWalks, Quoted(r.parent), Quoted(r.reference), Quoted(r.chain));
			if (row.drawn || !row.present)
				continue;
			const auto line = fmt::format("- {} '{}'{}{}: {}: {}.\n", kPlacementNames[placement], r.name, row.level ? fmt::format(" (level {})", row.level) : std::string(),
				row.distance >= 0.0f ? fmt::format(" {:.0f} units away", row.distance) : std::string(), row.outcome, row.detail);
			if (Distant(s.placement)) {
				if (distantListed++ < kListedDistant)
					listedDistant += line;
			} else if (otherListed++ < kListedOther)
				listedOther += line;
		}
		const std::size_t shapes = state.shapes.size();
		const std::uint64_t dropped = state.dropped;
		lock.unlock();

		std::string text =
			"Every water shape DCLF tracked over the capture's window, and the first reason, in the order the frame meets them, that one was not drawn:\n"
			"app-culled (a LOD gate holding its block, or the engine), held out of DCLF's set, drawn by the engine (refused or ineligible), without a\n"
			"slot, waiting, then DCLF's water cull on the GPU (frustum, HZB, not drawable). shapes.csv has a row per shape, lod-gates.csv a row per\n"
			"LOD gate. 'drawn' means DCLF's water ranges took it: water drawn and still missing on the screen was lost later, in the mask or the\n"
			"surface. Water the engine draws is not followed past the hand-over.\n\nFindings:\n";
		std::string general;
		if (!walks)
			general += "- No walk sampled the water: DCLF's scene work did not run in the window.\n";
		else if (!distantShapes)
			general += "- DCLF tracked no LOD water and no Unified Water tile at the window's end: the engine draws them, or they were not loaded.\n";
		if (!gpu.note.empty())
			general += fmt::format("- No GPU verdicts: {}.\n", gpu.note);
		const auto hidden = counts.find("hidden by a LOD gate");
		if (hidden != counts.end() && (hidden->second[0] || hidden->second[1]))
			general += fmt::format("- {} distant water shapes are hidden while a LOD gate holds their block. lod-gates.csv says how long each gate stayed open.\n",
				hidden->second[0] + hidden->second[1]);
		text += general.empty() && listedDistant.empty() && listedOther.empty() ? "- None: every tracked water shape was drawn.\n" : general;
		if (!listedDistant.empty())
			text += fmt::format("\nDistant water not drawn, nearest first ({} in all):\n{}", distantListed, listedDistant);
		if (!listedOther.empty())
			text += fmt::format("\nOther water not drawn, nearest first ({} in all):\n{}", otherListed, listedOther);
		text += fmt::format("\n{} shapes over {} walks{}.\n", shapes, walks, dropped ? fmt::format(" ({} past capacity left out)", dropped) : std::string());
		if (gpu.haveLatch)
			text += fmt::format("Colour latch: eye {:.0f} {:.0f} {:.0f}, cull mode {} (0 none, 1 frustum, 2 frustum and HZB), stamp {}.\n", gpu.latch.cullEye[0], gpu.latch.cullEye[1],
				gpu.latch.cullEye[2], gpu.latch.cullFlags & 0xFu, gpu.latch.visibilityStamp);
		text += "\nOutcomes by placement:\n";
		text += fmt::format("{:<24}", "outcome");
		for (const auto* name : kPlacementNames)
			text += fmt::format("{:>16}", name);
		text += "\n";
		for (const auto& [outcome, byPlacement] : counts) {
			text += fmt::format("{:<24}", outcome);
			for (const auto count : byPlacement)
				text += fmt::format("{:>16}", count);
			text += "\n";
		}

		std::vector<std::pair<std::string, std::string>> out;
		out.emplace_back("shapes.txt", std::move(text));
		out.emplace_back("shapes.csv", std::move(csv));
		out.emplace_back("lod-gates.csv", gates.empty() ? std::string("token,state\n") : gates);
		return out;
	}
}
