// Resolves the schedule against the registered passes, and adds an extension's epoch passes to the graph.

#include "SceneRenderer/Render/Epochs/ScheduleExecutor.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Passes/DrawHelpers.h"

#include <Render/RenderGraph/RenderGraph.h>
#include <algorithm>
#include <array>
#include <string>

namespace SceneRenderer::Draws
{
	namespace
	{
		/** @brief Owns its strings. */
		struct PassEntry
		{
			std::string key, passName, who;
			Api::PassKind kind = Api::PassKind::Compute;
			Api::PassQueue queue = Api::PassQueue::Default;
			decltype(Api::PassDef::make) make = nullptr;
			decltype(Api::PassDef::emit) emit = nullptr;
			decltype(Api::PassDef::setup) setup = nullptr;
			decltype(Api::PassDef::frameRows) frameRows = nullptr;
			bool cpuPipeline = false;
			bool recordAtExecution = false;
			bool gpuLate = false;
			bool viewName = false;  // passName contains "{view}"
			decltype(Api::PassDef::present) present = nullptr;
		};

		/** @brief passes' index. A hosted epoch's pass sits in its host's list with that epoch's row. hosts has a bit per hosted row. */
		struct ResolvedPass
		{
			std::uint32_t pass = 0;
			std::uint32_t hosted = kNoEpoch;
		};
		struct ResolvedEpoch
		{
			std::uint32_t row = 0;
			RenderGraphRuntime::Segment segment{};
			Api::ViewSetId view{};
			std::vector<ResolvedPass> passes;
			std::uint32_t hosts = 0;
		};

		constexpr std::string_view kViewToken = "{view}";
		// Its latch names the frame rows, so the pass that writes them runs first.
		constexpr std::string_view kDepthBuild = "core.z.build-draws";

		template <std::size_t N>
		constexpr std::array<std::uint32_t, N> NoEpochs()
		{
			std::array<std::uint32_t, N> epochs{};
			epochs.fill(kNoEpoch);
			return epochs;
		}

		// Written only during InstallFeatures, before DCLF's threads exist.
		struct Executor
		{
			std::vector<PassEntry> passes;
			// By shape, in the schedule's order.
			std::array<std::vector<ResolvedEpoch>, 3> epochs;
			decltype(Api::PassDef::frameRows) frameRows = nullptr;  // only one pass may have them
			bool resolved = false;
			// By epoch row.
			std::array<EpochTraits, kMaxEpochs> traits{};
			std::span<const Api::EpochDef> schedule;  // static, set once every row has its traits
			std::array<std::uint32_t, 2> mainEpochs = NoEpochs<2>();
			std::array<std::uint32_t, kShadowShapes> shadowEpochs = NoEpochs<kShadowShapes>();
			std::array<ViewEpochs, kViews> views{};
		};

		Executor& State()
		{
			static Executor executor;
			return executor;
		}

		/** @brief Replaces "{view}" with the view's prefix. */
		std::string NameOf(const PassEntry& a_entry, const Api::PassContext& a_context)
		{
			if (!a_entry.viewName)
				return a_entry.passName;
			auto name = a_entry.passName;
			const std::string_view prefix = a_context.View()->traits->prefix;
			for (auto at = name.find(kViewToken); at != std::string::npos; at = name.find(kViewToken, at + prefix.size()))
				name.replace(at, kViewToken.size(), prefix);
			return name;
		}

		static_assert(static_cast<int>(Api::EpochShape::Main) == static_cast<int>(ShapeKind::Main) &&
						  static_cast<int>(Api::EpochShape::Shadow) == static_cast<int>(ShapeKind::Shadow) &&
						  static_cast<int>(Api::EpochShape::View) == static_cast<int>(ShapeKind::View),
			"Api::EpochShape is Core's ShapeKind");

		/** @brief kNoEpoch for none. */
		std::uint32_t RowOf(std::span<const Api::EpochDef> a_schedule, std::string_view a_id)
		{
			const auto found = std::ranges::find(a_schedule, a_id, &Api::EpochDef::id);
			return found == a_schedule.end() ? kNoEpoch : static_cast<std::uint32_t>(found - a_schedule.begin());
		}

		/** @brief The rows' own consistency is checked where the schedule is written. Only the view sets are known here alone. */
		void ResolveEpochs(Executor& a_state, std::span<const Api::EpochDef> a_schedule)
		{
			if (a_schedule.size() > kMaxEpochs)
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the schedule has {} epochs, more than the revisions hold ({}): grow kMaxEpochs first", a_schedule.size(), kMaxEpochs));
			for (std::uint32_t row = 0; row < a_schedule.size(); ++row) {
				const auto& epoch = a_schedule[row];
				const auto shape = static_cast<ShapeKind>(epoch.shape);
				const auto set = shape == ShapeKind::View ? Extensions::ViewSetNamed(epoch.viewSet) : Api::ViewSetId{};
				if (shape == ShapeKind::View && !set)
					::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the schedule's epoch {} draws view set {}, which nobody registered", epoch.id, epoch.viewSet));
				auto& traits = a_state.traits[row];
				traits = { static_cast<RenderGraphRuntime::Segment>(epoch.segment), epoch.label, shape, shape == ShapeKind::View ? set.index : epoch.shapeIndex,
					RowOf(a_schedule, epoch.sharesWith), epoch.claims, RowOf(a_schedule, epoch.hostedBy) };
				if (traits.hostedBy != kNoEpoch)
					a_state.traits[traits.hostedBy].hostsMask |= 1u << row;
				const bool shares = traits.sharesWith != kNoEpoch;
				if (shape == ShapeKind::View) {
					auto& view = a_state.views[traits.index];
					view.epochs[shares] = row;
					view.segments[shares] = traits.segment;
					if (!shares)
						view.segments[1] = traits.segment;
				} else if (!shares) {
					(shape == ShapeKind::Main ? a_state.mainEpochs[traits.index] : a_state.shadowEpochs[traits.index]) = row;
				}
			}
			for (std::uint32_t v = 0; v < Extensions::ViewSetCount(); ++v)
				if (a_state.views[v].epochs[0] == kNoEpoch)
					::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the schedule records no epoch for view set {}", Extensions::ViewEntryOf(Api::ViewSetAt(v)).shape.name));
			a_state.schedule = a_schedule;
		}

		/** @brief Each view set's epochs, hosted ones at their place in the host's list, name each of the set's stages once and in order. */
		void CheckViewStages(const Executor& a_state)
		{
			for (std::uint32_t v = 0; v < Extensions::ViewSetCount(); ++v) {
				const auto& entry = Extensions::ViewEntryOf(Api::ViewSetAt(v));
				const auto stages = Api::ViewStages(entry.shape.targets);
				// An epoch comes after the one whose shape it shares, so a set's epochs are in frame order here.
				std::vector<std::string_view> named;
				for (std::uint32_t row = 0; row < a_state.schedule.size(); ++row) {
					for (auto key : a_state.schedule[row].passes) {
						std::uint32_t epoch = row;
						if (const auto at = key.find(Api::kHostedKey); at != std::string_view::npos) {
							epoch = RowOf(a_state.schedule, key.substr(0, at));
							key = key.substr(at + 1);
						}
						if (a_state.traits[epoch].shape == ShapeKind::View && a_state.traits[epoch].index == v)
							named.push_back(key);
					}
				}
				std::size_t from = 0;
				for (const auto stage : stages) {
					const auto found = std::find(named.begin() + static_cast<std::ptrdiff_t>(from), named.end(), stage);
					if (found == named.end() || std::count(named.begin(), named.end(), stage) != 1)
						::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the schedule names view set {}'s stage {} not exactly once, or out of their order",
																	   entry.shape.name, stage));
					from = static_cast<std::size_t>(found - named.begin()) + 1;
				}
			}
		}
	}

	void RegisterPassDef(const Api::PassDef& a_pass, std::string_view a_who)
	{
		auto& state = State();
		if (a_pass.key.empty() || !a_pass.make == !a_pass.emit || (a_pass.make && a_pass.passName.empty()) || (a_pass.emit && (a_pass.setup || a_pass.frameRows)) ||
			(a_pass.recordAtExecution && !a_pass.cpuPipeline && !a_pass.gpuLate))
			::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("{} registered an incomplete pass {}", a_who, a_pass.key));
		for (const auto& entry : state.passes)
			if (entry.key == a_pass.key)
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("{} registered pass {}, which {} has", a_who, a_pass.key, entry.who));
		state.passes.push_back({ std::string(a_pass.key), std::string(a_pass.passName), std::string(a_who), a_pass.kind, a_pass.queue, a_pass.make, a_pass.emit,
			a_pass.setup, a_pass.frameRows, a_pass.cpuPipeline, a_pass.recordAtExecution, a_pass.gpuLate,
			a_pass.passName.find(kViewToken) != std::string_view::npos, a_pass.present });
	}

	void ResolveSchedule(std::span<const Api::EpochDef> a_schedule)
	{
		auto& state = State();
		if (std::exchange(state.resolved, true))
			::RenderGraph::Fatal("Drawcall Limit Fix", "the schedule was resolved twice");
		ResolveEpochs(state, a_schedule);
		// The pass whose rows the depth commit's latch names. It runs before the depth build that reads them.
		constexpr std::uint32_t kNoPass = ~0u;
		std::uint32_t rowsPass = kNoPass;
		bool rowsScheduled = false;
		for (std::uint32_t i = 0; i < state.passes.size(); ++i) {
			if (!state.passes[i].frameRows)
				continue;
			if (rowsPass != kNoPass)
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("{}'s pass {} has frame rows, as {}'s pass {} does", state.passes[i].who, state.passes[i].key,
															   state.passes[rowsPass].who, state.passes[rowsPass].key));
			rowsPass = i;
		}
		for (std::uint32_t row = 0; row < a_schedule.size(); ++row) {
			const auto& epoch = a_schedule[row];
			const auto& traits = state.traits[row];
			if (traits.hostedBy != kNoEpoch)
				continue;
			ResolvedEpoch resolved{ row, traits.segment, traits.shape == ShapeKind::View ? Api::ViewSetAt(traits.index) : Api::ViewSetId{}, {}, traits.hostsMask };
			for (std::size_t k = 0; k < epoch.passes.size(); ++k) {
				auto key = epoch.passes[k];
				std::uint32_t hosted = kNoEpoch;
				if (const auto at = key.find(Api::kHostedKey); at != std::string_view::npos) {
					hosted = EpochById(key.substr(0, at));
					key = key.substr(at + 1);
				}
				std::uint32_t found = ~0u;
				for (std::uint32_t i = 0; i < state.passes.size() && found == ~0u; ++i)
					if (state.passes[i].key == key)
						found = i;
				if (found == ~0u)
					::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the schedule's epoch {} names pass {}, which nobody registered", epoch.id, key));
				// A setup's state is held with the scene's tables, which a Shadow epoch's context does not reach.
				if (state.passes[found].setup && epoch.shape == Api::EpochShape::Shadow)
					::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the schedule's epoch {} names pass {}, which has a setup, in a shadow epoch", epoch.id, key));
				if (found == rowsPass) {
					const auto later = epoch.passes.subspan(k + 1);
					if (row != state.mainEpochs[kDepthShape] || std::find(later.begin(), later.end(), kDepthBuild) == later.end())
						::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the schedule's epoch {} names pass {}, which has frame rows, outside the depth epoch before {}",
																	   epoch.id, key, kDepthBuild));
					rowsScheduled = true;
				}
				resolved.passes.push_back({ found, hosted });
			}
			state.epochs[static_cast<std::size_t>(traits.shape)].push_back(std::move(resolved));
		}
		CheckViewStages(state);
		if (rowsPass == kNoPass)
			return;
		if (!rowsScheduled)
			::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("pass {} has frame rows, but the schedule does not name it", state.passes[rowsPass].key));
		state.frameRows = state.passes[rowsPass].frameRows;
	}

	std::vector<std::shared_ptr<const void>> SetUpPassStates(rhi::Device a_device, const SceneBuffers& a_scene)
	{
		const auto& passes = State().passes;
		std::vector<std::shared_ptr<const void>> states(passes.size());
		const Api::PassSetup setup{ a_device, a_scene };
		for (std::size_t i = 0; i < passes.size(); ++i)
			if (passes[i].setup)
				states[i] = passes[i].setup(setup);
		return states;
	}

	Api::FrameRows PassFrameRows()
	{
		const auto frameRows = State().frameRows;
		return frameRows ? frameRows() : Api::FrameRows{};
	}

	std::uint32_t EpochCount()
	{
		return static_cast<std::uint32_t>(State().schedule.size());
	}

	const EpochTraits& EpochTraitsOf(std::uint32_t a_epoch)
	{
		return State().traits[a_epoch];
	}

	std::uint32_t EpochOfShape(ShapeKind a_shape, std::uint32_t a_index)
	{
		const auto& state = State();
		switch (a_shape) {
		case ShapeKind::Main:
			return a_index < state.mainEpochs.size() ? state.mainEpochs[a_index] : kNoEpoch;
		case ShapeKind::Shadow:
			return a_index < state.shadowEpochs.size() ? state.shadowEpochs[a_index] : kNoEpoch;
		default:
			return a_index < state.views.size() ? state.views[a_index].epochs[0] : kNoEpoch;
		}
	}

	std::uint32_t EpochById(std::string_view a_id)
	{
		return RowOf(State().schedule, a_id);
	}

	const ViewEpochs& ViewEpochsOf(ViewKind a_kind)
	{
		return State().views[ViewIndex(a_kind)];
	}

	bool CpuPipelineRecords(std::uint32_t a_epoch)
	{
		const auto& state = State();
		for (const auto& epochs : state.epochs)
			for (const auto& epoch : epochs)
				if (epoch.row == a_epoch)
					return std::any_of(epoch.passes.begin(), epoch.passes.end(), [&](const ResolvedPass& a_pass) {
						const auto& entry = state.passes[a_pass.pass];
						// A pass absent in this install does not make the epoch a site's.
						return entry.cpuPipeline && entry.make && (!entry.present || entry.present());
					});
		return false;
	}

	std::vector<std::uint32_t> ExtensionEpochs(Api::EpochShape a_shape, Api::ViewSetId a_view)
	{
		const auto& state = State();
		std::vector<std::uint32_t> out;
		const auto add = [&](RenderGraphRuntime::Segment a_segment) {
			const auto epoch = RenderGraphRuntime::EpochOf(a_segment);
			if (std::ranges::find(out, epoch) == out.end())
				out.push_back(epoch);
		};
		const auto& shapes = state.epochs[static_cast<std::size_t>(a_shape)];
		for (const auto& epoch : shapes)
			if (a_shape != Api::EpochShape::View || epoch.view == a_view)
				add(epoch.segment);
		// Main epochs that host a view's epochs draw from its resources too.
		if (a_shape == Api::EpochShape::View)
			for (const auto& host : state.epochs[static_cast<std::size_t>(Api::EpochShape::Main)])
				for (std::uint32_t row = 0; row < state.schedule.size(); ++row)
					if (((host.hosts >> row) & 1) && state.traits[row].index == a_view.index)
						add(host.segment);
		// Before the schedule is resolved.
		if (out.empty())
			for (std::uint32_t segment = 0; segment < static_cast<std::uint32_t>(RenderGraphRuntime::Segment::Count); ++segment)
				if (SceneRenderer::IsDclfSegment(static_cast<RenderGraphRuntime::Segment>(segment)))
					add(static_cast<RenderGraphRuntime::Segment>(segment));
		return out;
	}

	namespace
	{
		/** @brief Only a_graphEpoch's passes are made, UINT32_MAX for every epoch. */
		void GatherScheduled(const BuildState& a_build, Api::EpochShape a_shape, Api::ViewSetId a_view, std::uint32_t a_graphEpoch, std::vector<org::ExternalPassDesc>& a_out)
		{
			const auto& state = State();
			Api::PassContext base{};
			// The build state's, never the live resources or the attached conditions.
			base.build = &a_build;
			if (a_shape == Api::EpochShape::Main) {
				base.main = &a_build.main;
			} else if (a_shape == Api::EpochShape::Shadow) {
				base.shadow = &a_build.shadow;
			} else {
				// A hosted epoch's passes are in its host's extension.
				const auto& view = a_build.View(a_view);
				if (!view.main || !ViewPassesReady(view, *view.main))
					return;
				base.main = &view.main;
				base.view = &view.resources;
			}
			// The CPU pipeline's sites draw at their epochs' points, so its graph keeps only CPU-pipeline passes, all on the graphics queue.
			const bool cpu = a_build.conditions.cpuPipeline;
			const auto cpuPass = [](const PassEntry& a_entry) { return a_entry.cpuPipeline && a_entry.make; };
			for (const auto& epoch : state.epochs[static_cast<std::size_t>(a_shape)]) {
				if (a_shape == Api::EpochShape::View && epoch.view != a_view)
					continue;
				auto context = base;
				context.row = epoch.row;
				context.segment = epoch.segment;
				context.epoch = RenderGraphRuntime::EpochOf(epoch.segment);
				// Another epoch's graph would drop these passes.
				constexpr std::uint32_t kAllEpochs = UINT32_MAX;  // org::persistent::AllEpochs
				if (a_graphEpoch != kAllEpochs && context.epoch != kAllEpochs && context.epoch != a_graphEpoch)
					continue;
				// Each is added only while its view's passes can be.
				std::array<std::shared_ptr<ViewResources>, kViews> hostedViews{};
				std::vector<std::shared_ptr<ViewResources>> hosted;
				for (std::uint32_t row = 0; a_shape == Api::EpochShape::Main && row < state.schedule.size(); ++row) {
					if (!((epoch.hosts >> row) & 1))
						continue;
					const auto view = state.traits[row].index;
					auto resources = a_build.mainViews[view];
					const auto* viewBuild = resources ? a_build.ViewOf(resources.get()) : nullptr;
					if (viewBuild && ViewPassesReady(*viewBuild, *context.Main()))
						hosted.push_back(hostedViews[view] = std::move(resources));
				}
				context.hosted = hosted;
				Api::PassOut out(a_out, context.epoch);
				for (const auto& [index, hostedEpoch] : epoch.passes) {
					const auto& entry = state.passes[index];
					context.view = base.view;
					if (hostedEpoch != kNoEpoch) {
						const auto& view = hostedViews[state.traits[hostedEpoch].index];
						if (!view)
							continue;
						context.view = &view;
					}
					if (cpu ? !cpuPass(entry) : entry.recordAtExecution && !entry.gpuLate)
						continue;
					if (entry.present && !entry.present())
						continue;
					if (entry.emit) {
						if (!cpu)
							entry.emit(context, out);
						continue;
					}
					context.state = nullptr;
					if (entry.setup) {
						const auto& states = a_build.passStates;
						if (index >= states.size() || !states[index])
							continue;
						context.state = states[index];
					}
					if (auto pass = entry.make(context))
						AddPass(a_out, entry.kind, NameOf(entry, context), std::move(pass), context.epoch,
							cpu && entry.queue == Api::PassQueue::Compute ? Api::PassQueue::Default : entry.queue, entry.recordAtExecution);
				}
			}
		}

		class EpochExtension final : public org::IRenderGraphExtension
		{
		public:
			EpochExtension(std::shared_ptr<const BuildState> a_build, Api::EpochShape a_shape, Api::ViewSetId a_view, std::function<void(org::RenderGraph&)> a_register) :
				build(std::move(a_build)), shape(a_shape), view(a_view), registers(std::move(a_register)) {}

			void PrepareForBuild(org::RenderGraph& a_graph) override { registers(a_graph); }
			void GatherStructuralPasses(org::RenderGraph& a_graph, std::vector<org::ExternalPassDesc>& a_out) override
			{
				GatherScheduled(*build, shape, view, a_graph.PassEpochFilter(), a_out);
			}

		private:
			std::shared_ptr<const BuildState> build;  // held for the build
			Api::EpochShape shape;
			Api::ViewSetId view;
			std::function<void(org::RenderGraph&)> registers;
		};
	}

	std::unique_ptr<org::IRenderGraphExtension> MakeEpochExtension(std::shared_ptr<const BuildState> a_build, Api::EpochShape a_shape, Api::ViewSetId a_view,
		std::function<void(org::RenderGraph&)> a_register)
	{
		return std::make_unique<EpochExtension>(std::move(a_build), a_shape, a_view, std::move(a_register));
	}
}

namespace SceneRenderer::Api
{
	const Draws::GraphConditions& PassContext::Conditions() const
	{
		return Build().conditions;
	}

	bool PassContext::PhaseTwo() const
	{
		return Main()->hzb && ConfiguredCull() == CullMode::Occlusion;
	}

	bool PassContext::Interior() const
	{
		return Conditions().interior;
	}

	void PassOut::Add(std::string a_name, PassKind a_kind, std::shared_ptr<org::RenderPass> a_pass, PassQueue a_queue)
	{
		Draws::AddPass(out, a_kind, std::move(a_name), std::move(a_pass), epoch, a_queue);
	}
}
