
#include "SceneRenderer/Gpu/FrameValuesImpl.h"
#include "SceneRenderer/Gpu/SceneValueLane.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "Snapshot/Holders.h"
#include "Utils/ThreadSide.h"

namespace SceneRenderer
{
	namespace
	{
		// Row-major 3x4.
		void StoreTransform(const RE::NiTransform& a_transform, float (&a_out)[12])
		{
			const auto& r = a_transform.rotate.entry;
			const float s = a_transform.scale;
			for (int row = 0; row < 3; ++row) {
				a_out[row * 4 + 0] = r[row][0] * s;
				a_out[row * 4 + 1] = r[row][1] * s;
				a_out[row * 4 + 2] = r[row][2] * s;
			}
			a_out[3] = a_transform.translate.x;
			a_out[7] = a_transform.translate.y;
			a_out[11] = a_transform.translate.z;
		}

		// For the sun entry test: the bound, or an unbounded sphere.
		void StoreListedRoot(const RE::NiAVObject* a_node, float (&a_out)[4])
		{
			if (a_node && a_node->worldBound.radius >= 0.0f) {
				const auto& bound = a_node->worldBound;
				a_out[0] = bound.center.x;
				a_out[1] = bound.center.y;
				a_out[2] = bound.center.z;
				a_out[3] = bound.radius;
			} else {
				std::ranges::copy(kUnboundedSunEntry, a_out);
			}
		}

		void StoreFadeNode(const RE::NiAVObject& a_geometry, const RE::BSShaderProperty* a_property, float (&a_out)[4])
		{
			const auto node = LodFadeNodeOf(a_geometry, a_property);
			std::memcpy(a_out, node.data(), sizeof(a_out));
		}

		/** @brief a_geometry's depth-first index among a_node's geometries, null slots skipped. */
		bool OrdinalUnder(const RE::NiNode& a_node, const RE::BSGeometry& a_geometry, std::uint32_t& a_index)
		{
			for (const auto& child : Engine::Children(a_node)) {
				auto* object = child.get();
				if (!object)
					continue;
				if (object == &a_geometry)
					return true;
				if (object->AsGeometry())
					++a_index;
				else if (const auto* node = object->AsNode(); node && OrdinalUnder(*node, a_geometry, a_index))
					return true;
			}
			return false;
		}

		// From an object's parent chain. A property's fade node is a plain pointer that may be gone, so only a node on the live chain is read.
		struct Ancestors
		{
			const RE::NiNode* ordered = nullptr;
			const RE::NiNode* fadeNode = nullptr;
		};
		Ancestors AncestorsOf(const RE::NiAVObject& a_object, const void* a_fadeNode)
		{
			static const REL::Relocation<const RE::NiRTTI*> orderedRtti{ RE::BSOrderedNode::Ni_RTTI };
			Ancestors out;
			for (auto* node = a_object.parent; node; node = node->parent) {
				if (!out.ordered && node->GetRTTI() == orderedRtti.get())
					out.ordered = node;
				if (node == a_fadeNode)
					out.fadeNode = node;
			}
			return out;
		}

		void StoreForwardSort(const RE::BSGeometry& a_geometry, float (&a_out)[4])
		{
			a_out[0] = a_out[1] = a_out[2] = a_out[3] = 0.0f;
			const auto& data = a_geometry.GetGeometryRuntimeData();
			const auto* alpha = data.alphaProperty.get();
			bool blended = alpha && (alpha->alphaFlags & 1);
			if (!blended)
				if (const auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(data.shaderProperty.get()); lighting && lighting->material)
					blended = static_cast<const RE::BSLightingShaderMaterialBase*>(lighting->material)->materialAlpha < 1.0f;
			// A fading part (hint 9) draws with its root's parts as one group at the fade node's centre, last child first (AE 106570). Sorted by its
			// own bound, a faded head is a dark mask over the hair.
			const auto* property = data.shaderProperty.get();
			const auto* fadeNode = Engine::Lifetime::FadeNodeOf(a_geometry, property);
			const auto ancestors = AncestorsOf(a_geometry, fadeNode);
			const RE::NiNode* fading = nullptr;
			if (ancestors.fadeNode && const_cast<RE::BSFadeNode*>(fadeNode)->GetRuntimeData().currentFade < 1.0f)
				fading = ancestors.fadeNode;
			const RE::NiNode* ordered = ancestors.ordered ? ancestors.ordered : fading;
			std::uint32_t index = 0;
			if ((!blended && !fading) || !ordered || !OrdinalUnder(*ordered, a_geometry, index))
				return;
			const auto& bound = ordered->worldBound;
			a_out[0] = bound.center.x;
			a_out[1] = bound.center.y;
			a_out[2] = bound.center.z;
			a_out[3] = ForwardSortOrdinal(index, ordered == fading);
		}

		/** @brief World and bound, at rest: a drawn row's previous world is what was drawn. Returns the turn of a geometry under billboards. */
		PlacementRows::Turn SampleTransformHalf(const RE::BSGeometry& a_geometry, BindlessPlacement& a_out)
		{
			StoreTransform(a_geometry.world, a_out.world);
			std::ranges::copy(a_out.world, a_out.previousWorld);
			a_out.bound[0] = a_geometry.worldBound.center.x;
			a_out.bound[1] = a_geometry.worldBound.center.y;
			a_out.bound[2] = a_geometry.worldBound.center.z;
			a_out.bound[3] = a_geometry.worldBound.radius;
			return PlacementRows::SampleTurn(a_geometry, a_out);
		}

		/** @brief For the actor family's publishes, on the writer's thread. */
		PlacementRows::Turn SampleTransformPublished(const RE::BSGeometry& a_geometry, BindlessPlacement& a_row, bool& a_drawnIsWorld)
		{
			a_drawnIsWorld = DrawnWithoutMotion(a_geometry);
			return SampleTransformHalf(a_geometry, a_row);
		}
	}

	PlacementRows::Turn FrameValues::SampleRow(const RE::BSGeometry& a_geometry, const RE::NiAVObject* a_listedRoot, const RE::BSShaderProperty* a_fadeProperty,
		BindlessPlacement& a_out)
	{
		auto turn = SampleTransformHalf(a_geometry, a_out);
		StoreListedRoot(a_listedRoot, a_out.sunEntry);
		StoreFadeNode(a_geometry, a_fadeProperty, a_out.lodFadeNode);
		StoreForwardSort(a_geometry, a_out.forwardSort);
		return turn;
	}

	FrameValues::Impl::Impl()
	{
		MakeRegistered();
		WriterPublish::SetTransformSampler(&SampleTransformPublished);
		ScenePublish::ValueLane::SetSampler(&SampleTransformPublished);
	}

	FrameValues::FrameValues() :
		impl(std::make_unique<Impl>())
	{}

	FrameValues::~FrameValues() = default;

	FrameValues& FrameValues::Get()
	{
		static FrameValues values;
		return values;
	}

	bool FrameValues::RegisterHolders()
	{
		namespace H = ::Snapshot::Holders;
		void (*const endWorld)() = [] { Get().LeaveWorld(); };
		H::Register({ .name = "DCLF.FrameValues.Plans", .bound = H::Bound::World, .side = H::Side::Game, .count = [] {
						 const auto& s = *Get().impl;
						 return H::Count{ .items = s.plans.size() + s.unsampled.size() + (s.plan ? 1u : 0u) + s.rootViewMovers.size() + s.unsampledShading.size() };
					 },
			.holds = "a placement plan a sampling job reads (its engine references), a root view mover, or a shading item no job took",
			.end = endWorld,
			.order = H::EndOrder::FrameValues });
		H::Register({ .name = "DCLF.FrameValues.ChainHeld", .bound = H::Bound::World, .side = H::Side::Any, .count = [] { return H::Count{ .items = Get().impl->chainHeld.load(std::memory_order_relaxed) }; }, .holds = "a kept mover or root, or a written slot or item, as the chain's last turn left them", .end = endWorld, .order = H::EndOrder::FrameValues });
		return true;
	}

	namespace
	{
		[[maybe_unused]] const bool g_frameValuesHolders = FrameValues::RegisterHolders();
	}

	void FrameValues::Impl::FrameStartRegistered(const std::shared_ptr<const FrameGlobals>& a_globals, bool a_perRender)
	{
		const Api::FrameRowSetFrameStart start{ a_globals };
		for (const auto& entry : Extensions::RegisteredRowSets())
			if (entry.frameStart && entry.perRender == a_perRender)
				entry.frameStart(start);
	}

	void FrameValues::Impl::ApplyRootViewPlans(const std::vector<std::shared_ptr<const Plan>>& a_plans)
	{
		for (const auto& applied : a_plans) {
			if (!applied)
				continue;
			if (applied->reset) {
				for (auto& [geometry, item] : rootViewMovers)
					ReleaseItem(item);
				rootViewMovers.clear();
			}
			for (const void* geometry : applied->moversLeft)
				if (const auto it = rootViewMovers.find(geometry); it != rootViewMovers.end()) {
					ReleaseItem(it->second);
					rootViewMovers.erase(it);
				}
			for (const auto& item : applied->movers) {
				if (!item.geometry)
					continue;
				const auto it = rootViewMovers.find(item.geometry.get());
				if (it != rootViewMovers.end()) {
					ReleaseItem(it->second);
					if (item.firstPerson)
						it->second = item;
					else
						rootViewMovers.erase(it);
				} else if (item.firstPerson) {
					rootViewMovers.emplace(item.geometry.get(), item);
				}
			}
		}
	}

	void FrameValues::Impl::QueuePlans(std::vector<std::shared_ptr<const Plan>>& a_plans)
	{
		for (auto& queued : a_plans)
			if (queued) {
				unsampled.push_back(queued);
				plan = std::move(queued);
			}
	}

	void FrameValues::Impl::MakeRegistered()
	{
		const auto entries = Extensions::RegisteredRowSets();
		registered = std::make_unique<Registered[]>(entries.size());
		for (std::size_t i = 0; i < entries.size(); ++i) {
			registered[i].entry = &entries[i];
			poolRefLatches.push_back(std::make_shared<RenderGraph::RefLatch>());
		}
		registeredIndex.assign(entries.size(), 0u);
		registeredCount = entries.size();
		confirmed.assign(kFrameValueBuffers + entries.size(), {});
		pending.assign(kFrameValueBuffers + entries.size(), {});
		if (confirmed.size() > 64)
			::RenderGraph::Fatal("Drawcall Limit Fix", "more frame row sets than the upload job's gathered mask holds");
	}

	void FrameValues::Impl::KickRegistered(Job& a_job, const FrameGlobals* a_globals, bool a_perRender)
	{
		const std::size_t count = registeredCount;
		if (count != Extensions::RegisteredRowSets().size())
			::RenderGraph::Fatal("Drawcall Limit Fix", "the frame values were made before every feature registered its pools");
		a_job.registered.resize(count);
		const Api::FrameRowSetKick kick{ a_job.seq, a_globals, a_job.shadingSlots };
		for (std::size_t i = 0; i < count; ++i) {
			if (registered[i].entry->perRender == a_perRender)
				a_job.registered[i].input = registered[i].entry->kick(kick).input;
		}
	}

	void FrameValues::Impl::SampleRootViews(const std::vector<std::shared_ptr<const Plan>>& a_plans, const SetSnapshot& a_claims, std::vector<RootViewSample>& a_out)
	{
		// Nothing but the main thread writes the first-person skeleton, so it is read here, after its update and before Main::Draw moves it.
		std::vector<const void*> watched;
		if (SkinPartitionWatch::Any())
			SkinPartitionWatch::Collect(watched);
		std::vector<std::uint8_t> taken;
		ankerl::unordered_dense::map<const void*, std::shared_ptr<const WriterPublish::BonePivots>> pivotsNow;
		const std::uint8_t rootPhases = Extensions::Views().rootPhases;
		auto take = [&](const Plan::Item& a_item) {
			if (!a_item.firstPerson || !a_item.geometry || a_item.slot == kNoObjectSlot || !(a_claims.PhasesOf(a_item.geometry.get()) & rootPhases))
				return;
			if (taken.size() <= a_item.slot)
				taken.resize(a_item.slot + 1, 0);
			if (std::exchange(taken[a_item.slot], 1))
				return;
			auto& sample = a_out.emplace_back();
			sample.slot = a_item.slot;
			sample.layerSlot = a_item.layerSlot;
			sample.slotGeneration = a_item.slotGeneration;
			sample.layerGeneration = a_item.layerGeneration;
			sample.geometry = a_item.geometry.get();
			auto& geometry = *a_item.geometry;
			sample.turn = SampleRow(geometry, a_item.listedRoot.get(), geometry.GetGeometryRuntimeData().shaderProperty.get(), sample.row);
			if (a_item.layerSlot != kNoObjectSlot) {
				sample.layer = sample.row;
				StoreFadeNode(geometry, LayerPropertyOf(geometry), sample.layer.lodFadeNode);
			}
			if (!a_item.boneRows)
				return;
			sample.boneOffset = a_item.boneOffset;
			sample.boneRows = a_item.boneRows;
			sample.blockGeneration = a_item.blockGeneration;
			if (a_item.skinPartition && std::ranges::find(watched, a_item.skinPartition) != watched.end())
				MeshReleaseWatch::NoteHolder(a_item.geometry, nullptr, a_item.skinPartition);
			const float* palette = nullptr;
			if (!SceneRenderer::SkinPalettes::Sample(geometry, a_item.boneRows, palette))
				return;
			const auto* paletteRows = reinterpret_cast<const PaletteRow*>(palette);
			sample.palette.assign(paletteRows, paletteRows + a_item.boneRows);
			// Shared from the last sample's while the skin's bind is the same.
			const auto* skin = geometry.GetGeometryRuntimeData().skinInstance.get();
			if (const auto* data = skin ? skin->skinData.get() : nullptr; data && data->GetBoneCount() * 3 == a_item.boneRows) {  // lifetime-ok: as the palette update above
				const auto last = rootViewPivots.find(&geometry);
				sample.pivots = WriterPublish::PivotsOf(*data, last != rootViewPivots.end() ? last->second : nullptr);
				pivotsNow.insert_or_assign(&geometry, sample.pivots);
			}
		};
		for (const auto& [geometry, item] : rootViewMovers)
			take(item);
		for (auto it = a_plans.rbegin(); it != a_plans.rend(); ++it)
			if (*it)
				for (const auto& item : (*it)->written)
					take(item);
		rootViewPivots.swap(pivotsNow);
	}

	void FrameValues::CaptureDeriveNodes(std::vector<ShadingItem>& a_shading)
	{
		ankerl::unordered_dense::map<const void*, std::shared_ptr<const std::array<std::byte, kDeriveNodeBytes>>> copies;
		for (auto& item : a_shading) {
			auto* property = item.property.get();
			if (!property || !item.geometry || Extensions::PortOfRtti(property->GetRTTI()) || !Api::DerivesShading(property->flags.underlying()))
				continue;
			const auto* fadeNode = Engine::Lifetime::FadeNodeOf(*item.geometry, property);
			if (!fadeNode || fadeNode == Engine::EmptyFadeNode())
				continue;
			auto& copy = copies[fadeNode];
			if (!copy) {
				auto bytes = std::make_shared<std::array<std::byte, kDeriveNodeBytes>>();
				std::memcpy(bytes->data(), static_cast<const void*>(fadeNode), kDeriveNodeBytes);
				copy = std::move(bytes);
			}
			item.fadeNodeCopy = copy;
		}
	}

	struct FrameValues::RootViews
	{
		std::vector<Impl::RootViewSample> samples;
	};

	std::shared_ptr<FrameValues::RootViews> FrameValues::TakeRootViews(const std::vector<std::shared_ptr<const PlacementPlan>>& a_plans,
		const SetSnapshot* a_claims)
	{
		auto& s = *impl;
		s.ApplyRootViewPlans(a_plans);
		auto views = std::make_shared<RootViews>();
		if (a_claims)
			s.SampleRootViews(a_plans, *a_claims, views->samples);
		// A main-thread write point: the shapes the sampling jobs and the scene lane named are read here.
		MeshReleaseWatch::CheckHolders();
		MaterialWrites::ReadAfterSetters();
		return views;
	}

	std::uint64_t FrameValues::KickSample(std::vector<std::shared_ptr<const PlacementPlan>> a_plans, std::vector<ShadingItem> a_shading,
		std::vector<ShadingFieldValue> a_fieldValues, std::shared_ptr<const FrameGlobals> a_globals, std::shared_ptr<RootViews> a_rootViews)
	{
		auto& s = *impl;
		const auto& building = Snapshot::Building();
		TracyCZoneN(kStart, "CS.DCLF.FV.K.FrameStartRegistered", true);
		// Whether or not the ticket has a sampling job. Before the game-side row sets' kicks, which take what the frame starts read.
		Impl::FrameStartRegistered(a_globals, false);
		TracyCZoneEnd(kStart);
		// The perRender row sets' frame starts feed only uploads, so they run after the sampling job is dispatched: texture transforms read every
		// installed entry, which is slow.
		struct PerRenderFrameStarts
		{
			const std::shared_ptr<const FrameGlobals>& globals;
			~PerRenderFrameStarts()
			{
				DCLF_ZONE("CS.DCLF.FV.K.FrameStartPerRender");
				Impl::FrameStartRegistered(globals, true);
			}
		} perRenderFrameStarts{ a_globals };
		TracyCZoneN(kPlans, "CS.DCLF.FV.K.Plans", true);
		// Untaken items are older, so they go first.
		s.unsampledShading.insert(s.unsampledShading.end(), std::make_move_iterator(a_shading.begin()), std::make_move_iterator(a_shading.end()));
		s.unsampledFieldValues.insert(s.unsampledFieldValues.end(), a_fieldValues.begin(), a_fieldValues.end());
		s.QueuePlans(a_plans);
		TracyCZoneEnd(kPlans);
		// Startup tickets come before the upload queue exists: their inputs wait for the first sampling job.
		if (!Available())
			return s.sampleSeq;
		TracyCZoneN(kJob, "CS.DCLF.FV.K.SampleJob", true);
		// Plans hold engine references, so they are released here, in the game half, once their job is done.
		const auto sampled = s.sampledSeq.load(std::memory_order_acquire);
		while (!s.plans.empty() && s.plans.front().first <= sampled)
			s.plans.pop_front();
		static const Plan kEmpty{};
		const std::uint64_t seq = ++s.sampleSeq;
		Impl::Job job;
		job.seq = seq;
		job.plan = s.plan ? s.plan.get() : &kEmpty;
		for (auto& unsampled : s.unsampled) {
			job.written.push_back(unsampled.get());
			s.plans.emplace_back(seq, std::move(unsampled));
		}
		s.unsampled.clear();
		job.shadingItems = std::exchange(s.unsampledShading, {});
		job.fieldValues = std::exchange(s.unsampledFieldValues, {});
		job.shadingSlots = job.plan->slots;
		for (const auto& item : job.shadingItems)
			if (item.slot != kNoObjectSlot)
				job.shadingSlots = std::max<std::size_t>(job.shadingSlots, std::size_t(item.slot) + 1);
		for (const auto& value : job.fieldValues)
			if (value.slot != kNoObjectSlot)
				job.shadingSlots = std::max<std::size_t>(job.shadingSlots, std::size_t(value.slot) + 1);
		job.globals = a_globals;
		job.sim = building ? building->sim : nullptr;
		// For the presentation blend: Main records' time is the snapshot's capture, Lane records' their step's lane time. None while the snapshot has
		// Motion Interpolation off. The first-person anchor is taken either way, since those members are placed relative to it.
		const auto* sample = building ? &Snapshot::GameCameraAccess::Sample(*building) : nullptr;
		if (sample && sample->valid) {
			const auto& view = sample->view;
			job.times.camera = Impl::BlendCameraOf(view.rotation, sample->hasFirstPersonEye ? sample->firstPersonEye : view.position);
			job.times.haveCamera = true;
		}
		if (building && building->motionInterp) {
			namespace Presentation = Snapshot::PresentationClock;
			if (sample->valid && sample->timeNs)
				job.times.clock[static_cast<std::size_t>(Presentation::Clock::Main)] = Presentation::MainTime(*building);
			if (job.sim)
				job.times.clock[static_cast<std::size_t>(Presentation::Clock::Lane)] = Presentation::LaneTime(*job.sim);
		}
		// Before the job takes its place on the chain, so an upload kicked after it sees the slots.
		for (auto held = s.shadingSlots.load(std::memory_order_relaxed);
			job.shadingSlots > held && !s.shadingSlots.compare_exchange_weak(held, job.shadingSlots, std::memory_order_acq_rel);) {}
		TracyCZoneEnd(kJob);
		TracyCZoneN(kReg, "CS.DCLF.FV.K.KickRegistered", true);
		s.KickRegistered(job, a_globals.get(), false);
		TracyCZoneEnd(kReg);
		TracyCZoneN(kRoot, "CS.DCLF.FV.K.PaletteKicksAndRootViews", true);
		for (std::size_t c = 0; c < job.paletteInputs.size(); ++c)
			if (const auto* entry = Extensions::PaletteRows(static_cast<Api::FrameValueItemClass>(c + 1)); entry && entry->kick)
				entry->kick({ seq, job.paletteInputs[c] });
		// Sampled by the game half before Main::Draw's first-person shift (AE 107123).
		if (a_rootViews)
			job.rootViewSamples = std::move(a_rootViews->samples);
		TracyCZoneEnd(kRoot);
		if (s.plan)
			s.plans.emplace_back(seq, s.plan);
		DCLF_ZONE("CS.DCLF.FV.K.DispatchSample");
		auto pending = std::make_shared<Impl::PendingSample>();
		pending->job = std::move(job);
		// Its place in kick order first, then its table, which may already be made.
		s.chain.PushSampling(seq, [&s, pending] {
			if (!::RenderGraph::Frame::SharedExecutor().DispatchFrameCritical(::RenderGraph::Frame::DetachedScope(), "frame values sampling", [&s, pending](const auto&) { s.RunPendingSample(*pending); }))
				::RenderGraph::Fatal("Drawcall Limit Fix", "the frame values' sampling was refused by DCLF's executor");
		});
		// After the plans were adopted: what they name is in the table.
		ScenePublish::SendCut([&s, pending, seq](const std::shared_ptr<const ScenePublish::SceneTable>& a_table) {
			pending->job.scene = a_table;
			if (!s.chain.Ready(seq))
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the frame values' sampling job {} is not on the chain when its scene table is made", seq));
		});
		return seq;
	}

	std::uint64_t FrameValues::NextSample() const { return impl->sampleSeq + 1; }

	std::uint64_t FrameValues::SettledSample() const { return impl->settledSample.load(std::memory_order_acquire); }

	void FrameValues::LeaveWorld()
	{
		auto& s = *impl;
		// Only the plans of finished jobs go now. The rest go with the world-end job below, after those jobs on the chain: the newest plan names every
		// geometry of the world, and no kick comes before the next world's to let go of it.
		const auto sampled = s.sampledSeq.load(std::memory_order_acquire);
		while (!s.plans.empty() && s.plans.front().first <= sampled)
			s.plans.pop_front();
		auto unfinished = std::make_shared<std::vector<std::shared_ptr<const Plan>>>();
		for (auto& [seq, plan] : s.plans)
			unfinished->push_back(std::move(plan));
		s.plans.clear();
		for (auto& plan : s.unsampled)
			unfinished->push_back(std::move(plan));
		s.unsampled.clear();
		if (s.plan)
			unfinished->push_back(std::move(s.plan));
		for (auto& [geometry, item] : s.rootViewMovers)
			ReleaseItem(item);
		s.rootViewMovers.clear();
		// Left by kicks before the upload queue existed. They name the world's objects by slots that the next world gives to others, and the scene lane
		// names every slot again there.
		s.unsampledShading.clear();
		s.unsampledFieldValues.clear();
		// Without the upload queue no sampling job ran and none reads the plans. They hold engine references, so the main thread lets go of them.
		if (!Available()) {
			Snapshot::Retire::PushOwner(std::move(unfinished));
			return;
		}
		const std::uint64_t seq = ++s.sampleSeq;
		s.chain.PushSampling(seq, [&s, seq, unfinished = std::move(unfinished)]() mutable {
			if (!::RenderGraph::Frame::SharedExecutor().DispatchFrameCritical(::RenderGraph::Frame::DetachedScope(), "frame values world end", [&s, seq, unfinished = std::move(unfinished)](const auto&) mutable {
					s.ClearKept();
					s.ClearWrittenSlots();
					s.HandKeptSet();
					Snapshot::Retire::PushOwner(std::move(unfinished));
					s.NoteSampleDone(seq);
					s.chain.End();
				}))
				::RenderGraph::Fatal("Drawcall Limit Fix", "the frame values' world end was refused by DCLF's executor");
		});
		// It reads no scene table and no engine memory.
		if (!s.chain.Ready(seq))
			::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the frame values' world end {} is not on the chain", seq));
	}

	namespace
	{
		Direct::SphereCamera SphereCameraOf(const Snapshot::CameraView& a_view)
		{
			const auto& at = a_view.position;
			const auto& rotation = a_view.rotation.entry;
			Direct::SphereCamera camera{ .valid = true,
				.worldHidden = Scene::FrameView::Get().MapHidesWorld(),
				.eye = { at.x, at.y, at.z },
				.forward = { rotation[0][0], rotation[1][0], rotation[2][0] } };
			if (const float top = a_view.frustum.fTop, right = a_view.frustum.fRight; top > 0.0f) {
				camera.pixelsPerRadian = static_cast<float>(RE::BSGraphics::Renderer::GetScreenSize().height) / (2.0f * top);
				camera.cosine = 1.0f / std::sqrt(1.0f + top * top + right * right);
			}
			return camera;
		}
	}

	bool FrameValues::Kick(std::shared_ptr<const FrameGlobals> a_globals, std::uint64_t a_ticketSample)
	{
		ThreadSide::ExpectRender("the frame values' kick");
		auto& s = *impl;
		s.kicked = false;
		TracyCZoneN(kBind, "CS.DCLF.FV.K.BindAndRetire", true);
		s.RetireFieldOwners();
		// Tells the next upload what the versions hold.
		const bool lastScattered = s.staging && s.scatterTaken;
		s.staging = {};
		s.scatterTaken = false;
		s.late.active = false;
		TracyCZoneEnd(kBind);
		auto* host = RenderGraphRuntime::Get().Host();
		auto timeline = RenderGraphRuntime::Get().FrameWaitTimeline();
		if (!host || !timeline) {
			// Only before the first graph. Later it would take every object off the screen.
			if (s.seq)
				::RenderGraph::Fatal("Drawcall Limit Fix", !host ? "the frame values lost the render graph" : "the frame values lost the frame wait timeline");
			if (host)
				host->SetFrameWaitValue(0);
			// With no backing leased, no index can name a backing the pool may release.
			s.late.plan = nullptr;
			frameIndex = paletteIndex = shadingIndex = 0;
			std::fill(s.registeredIndex.begin(), s.registeredIndex.end(), 0u);
			s.targets.clear();
			return false;
		}
		TracyCZoneN(kJob, "CS.DCLF.FV.K.Job", true);
		const std::uint64_t seq = ++s.seq;
		s.kickedSeq.store(seq, std::memory_order_release);
		Impl::Job job;
		job.upload = true;
		job.seq = seq;
		// Every sampling job kicked before it raised these.
		job.fieldResources = s.frameFieldOwners = std::make_shared<Impl::ResourceOwners>();
		job.shadingSlots = s.shadingSlots.load(std::memory_order_acquire);
		job.globals = a_globals;
		job.ticketSample = a_ticketSample;
		// The frame camera's take starts the render's presentation clocks, so make sure it ran.
		if (Snapshot::PresentationClock::Available()) {
			const auto& drawnCamera = Snapshot::FrameCamera::View();
			job.present = Snapshot::PresentationClock::Current();
			if (drawnCamera.valid) {
				RE::NiPoint3 eye = drawnCamera.position;
				Snapshot::FrameCamera::FirstPersonEye(eye);
				job.place = Impl::BlendCameraOf(drawnCamera.rotation, eye);
				job.havePlace = true;
			}
			job.bodyTurn = Snapshot::FrameCamera::PlayerBodyTurn();
		}
		// Faces the held class blocks (late look and the presentation blend move it off the game's).
		if (const auto& drawnCamera = Snapshot::FrameCamera::View(); drawnCamera.valid) {
			job.drawnCamera = Impl::PaletteCameraOf(Impl::BlendCameraOf(drawnCamera.rotation, drawnCamera.position));
			job.sphereCamera = SphereCameraOf(drawnCamera);
		}
		job.viewBatches = viewBatches;
		job.forwardRows = std::exchange(forwardRows, nullptr);
		job.lastScattered = lastScattered;
		job.changesReady = s.changesReady = s.changesWanted ? std::make_shared<org::async::OnceGate>() : nullptr;
		s.targets.assign(kFrameValueBuffers + s.registeredCount, {});
		if (auto memory = IndirectDraws::Get().AdoptedFrameValues(s.targets)) {
			using ::RenderGraph::FrameClock;
			const std::uint64_t frame = FrameClock::BeginFrame();
			const std::uint32_t slice = FrameClock::SlotOf(frame);
			// The frame that last took the slice is done on the GPU: the pace step waited for it (WaitFrameSlot). Its job is done too, since
			// the uploads run in order.
			if (const auto last = std::exchange(s.sliceFrames[slice], frame); last && FrameClock::GpuCompleted() < last)
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("frame {} takes the staging of frame {}, which the GPU still reads (it finished {})", frame, last, FrameClock::GpuCompleted()));
			s.staging = job.staging = { std::move(memory), slice };
		}
		job.targets = s.targets;
		TracyCZoneEnd(kJob);
		TracyCZoneN(kReg, "CS.DCLF.FV.K.KickRegistered", true);
		s.KickRegistered(job, a_globals.get(), true);
		TracyCZoneEnd(kReg);
		TracyCZoneN(kLease, "CS.DCLF.FV.K.LatePoses", true);
		// A frame with a plan writes the late twins and draws from them after the depth commit.
		s.late.active = s.late.plan && s.IndexOf(FrameValueBuffer::PlacementsLate) && s.IndexOf(FrameValueBuffer::PalettesLate);
		job.latePlan = s.late.active ? std::move(s.late.plan) : nullptr;
		s.late.plan = nullptr;
		TracyCZoneEnd(kLease);
		job.timeline = std::move(timeline);
		DCLF_ZONE("CS.DCLF.FV.K.Dispatch");
		frameIndex = s.IndexOf(FrameValueBuffer::Placements);
		paletteIndex = s.IndexOf(FrameValueBuffer::Palettes);
		shadingIndex = s.IndexOf(FrameValueBuffer::Shading);
		for (std::size_t i = 0; i < s.registeredIndex.size(); ++i)
			s.registeredIndex[i] = s.targets[kFrameValueBuffers + i].srvIndex;
		// Batches submitted from here wait for the frame's values. The upload job always signals.
		host->SetFrameWaitValue(seq);
		s.kicked = true;
		// A present may wait only for work whose signal is already submitted, and the job signals from the CPU. So the submission thread lets the job
		// finish before it presents the frame.
		RenderGraphRuntime::Get().WaitBeforePresent([signal = job.timeline, seq] {
			if ((*signal)->GetCompletedValue() >= seq)
				return;
			DCLF_ZONE("CS.DCLF.FrameValues.PresentWaitsSignal");
			(void)(*signal)->HostWait(seq);
		});
		// From here the job is certain to run: its dispatch cannot fail quietly.
		job.cullPromise = Direct::TakeCullPromise();
		auto upload = std::make_shared<Impl::Job>(std::move(job));
		s.chain.PushUpload(a_ticketSample, [&s, upload] {
			if (!::RenderGraph::Frame::SharedExecutor().DispatchFrameCritical(::RenderGraph::Frame::DetachedScope(), "frame values", [&s, upload](const auto&) {
					s.RunUpload(*upload);
				}))
				::RenderGraph::Fatal("Drawcall Limit Fix", "the frame values' producer was refused by DCLF's executor");
		});
		return true;
	}

	void FrameValues::SetLatePoses(std::shared_ptr<const LatePoses::FramePlan> a_plan)
	{
		ThreadSide::ExpectRender("the frame values' late poses");
		impl->late.plan = std::move(a_plan);
	}

	void FrameValues::UseLatePoses()
	{
		ThreadSide::ExpectRender("the frame values' late poses");
		auto& s = *impl;
		if (!s.kicked || !s.late.active)
			return;
		frameIndex = s.IndexOf(FrameValueBuffer::PlacementsLate);
		paletteIndex = s.IndexOf(FrameValueBuffer::PalettesLate);
	}

	void FrameValues::SetBuffers(FrameValueBuffers a_buffers)
	{
		impl->setBuffers.store(std::make_shared<const FrameValueBuffers>(std::move(a_buffers)), std::memory_order_release);
	}

	FrameValueBuffers FrameValues::Buffers() const
	{
		const auto buffers = impl->setBuffers.load(std::memory_order_acquire);
		return buffers ? *buffers : FrameValueBuffers{};
	}

	std::shared_ptr<const org::LatchBlock> FrameValues::ScatterLatch()
	{
		std::call_once(impl->scatterLatchMade, [this] { impl->scatterLatch = org::LatchBlock::Create("cs.dclf.frame-values.scatter", FrameValuesScatter::kLatchBytes); });
		return impl->scatterLatch;
	}

	void FrameValues::LatchScatter(const org::RunRef& a_run)
	{
		ThreadSide::ExpectRender("the frame values' scatter latch");
		auto& s = *impl;
		const auto latch = ScatterLatch();
		if (!s.kicked || !s.staging || s.scatterTaken) {
			// The block is cleared before each submission, so this zero only makes the skip explicit.
			constexpr std::uint32_t kNone[2]{};
			latch->Write(a_run, 0, std::as_bytes(std::span(kNone)));
			return;
		}
		const std::uint32_t words[2]{ s.staging.memory->SrvIndex(), s.staging.memory->Offset(s.staging.slice) };
		latch->Write(a_run, 0, std::as_bytes(std::span(words)), s.staging.memory);
		s.scatterTaken = true;
	}

	bool FrameValues::ScatterTaken() const { return impl->scatterTaken; }

	void FrameValues::ReturnScatter()
	{
		ThreadSide::ExpectRender("the frame values' scatter");
		impl->scatterTaken = false;
	}

	void FrameValues::DeclareReads(org::RenderPassBuilder& a_builder, std::uint32_t a_sets)
	{
		DeclareReadsExcept(a_builder, a_sets, ~std::size_t(0));
	}

	void FrameValues::DeclareReadsBySlot(org::RenderPassBuilder& a_builder)
	{
		if (const auto wait = FrameWaitBuffer())
			(void)a_builder.ShaderResource(*wait, std::span<const org::SrvView>{});
	}

	void FrameValues::DeclareRowSetWrite(org::RenderPassBuilder& a_builder, Api::FrameRowSetId a_pool, std::uint32_t a_sets, RenderGraph::DeclaredRefs& a_out)
	{
		const auto buffers = Buffers();
		const std::size_t set = a_pool ? kFrameValueBuffers + a_pool.index : ~std::size_t(0);
		// A pass declares a buffer for one access, so the written pool is not also declared read.
		DeclareReadsExcept(a_builder, a_sets, set);
		if (set >= buffers.size() || !buffers[set] || a_pool.index >= impl->poolRefLatches.size())
			return;
		RenderGraph::DeclareRef(a_builder, *buffers[set], RenderGraph::RefAccess::Write, fmt::format("frame value pool {}", a_pool.index),
			impl->poolRefLatches[a_pool.index], a_out);
	}

	void FrameValues::DeclareReadsExcept(org::RenderPassBuilder& a_builder, std::uint32_t a_sets, std::size_t a_skip)
	{
		// With the late twins, which a pass may read after the depth commit.
		const auto set = Buffers();
		if (set.empty())
			return;
		const auto declare = [&](std::size_t a_set) {
			if (a_set < set.size() && a_set != a_skip && set[a_set])
				a_builder.ShaderResource(*set[a_set]);
		};
		const auto declareSet = [&](FrameValueBuffer a_buffer) { declare(static_cast<std::size_t>(a_buffer)); };
		if (a_sets & kReadPlacements) {
			declareSet(FrameValueBuffer::Placements);
			declareSet(FrameValueBuffer::PlacementsLate);
		}
		if (a_sets & kReadPalettes) {
			declareSet(FrameValueBuffer::Palettes);
			declareSet(FrameValueBuffer::PalettesLate);
		}
		if (a_sets & kReadShading)
			declareSet(FrameValueBuffer::Shading);
		if (a_sets & kReadRowSets)
			for (std::size_t i = kFrameValueBuffers; i < set.size(); ++i)
				declare(i);
	}

	std::shared_ptr<org::VersionedBuffer> FrameValues::FrameWaitBuffer()
	{
		auto& s = *impl;
		std::call_once(s.frameWaitBufferMade, [&s] {
			const auto make = [](const char* a_name) {
				auto buffer = org::Buffer::CreateUnmaterializedStructuredBuffer(rhi::ContentLifetime::Persistent, 1, 4, false);
				buffer->SetName(a_name);
				buffer->Materialize();
				return buffer;
			};
			// What declarations resolve to. Its one version is never read.
			s.frameWaitBuffer = org::VersionedBuffer::CreateLateBound(make("cs.dclf.frame-values.wait.stand-in"), org::VersionedBuffer::LateReady::FrameWait);
			(void)s.frameWaitBuffer->PublishLate(make("cs.dclf.frame-values.wait"));
		});
		return s.frameWaitBuffer;
	}

	void FrameValues::EndFrame()
	{
		ThreadSide::ExpectRender("the frame values' frame end");
		auto& s = *impl;
		if (!s.kicked)
			return;
		s.kicked = false;
		// A job still running keeps its rows. The next one replaces them after the next Kick.
		if (s.done.load(std::memory_order_acquire) >= s.seq) {
			s.renderRows.reset();
			s.renderPalettes.reset();
			s.renderShading.reset();
			s.drawnChanges.rows = nullptr;
		}
		s.RetireFieldOwners();
	}

	const org::async::KeptChunks<BindlessPlacement>* FrameValues::RowsIfDone() const { return impl->UploadDone() ? impl->renderRows.get() : nullptr; }

	org::async::KeptElements<BindlessPlacement> FrameValues::SharedRowsIfDone() const { return RowsIfDone() ? impl->renderRows : nullptr; }

	const org::async::KeptChunks<FrameValues::PaletteRow>* FrameValues::PalettesIfDone() const { return impl->UploadDone() ? impl->renderPalettes.get() : nullptr; }

	const org::async::KeptChunks<BindlessShading>* FrameValues::ShadingIfDone() const { return impl->UploadDone() ? impl->renderShading.get() : nullptr; }

	std::uint32_t FrameValues::RowSetIndex(Api::FrameRowSetId a_pool) const
	{
		const auto& indices = impl->registeredIndex;
		return a_pool.index < indices.size() ? indices[a_pool.index] : 0u;
	}

	namespace
	{
		/** @brief Kick sets the targets before it kicks the pools, which may read them. */
		const FrameValueTarget* RowSetTarget(const FrameValueTargets& a_targets, Api::FrameRowSetId a_pool)
		{
			const std::size_t b = kFrameValueBuffers + a_pool.index;
			return a_pool && b < a_targets.size() && a_targets[b].ref ? &a_targets[b] : nullptr;
		}
	}

	std::uint64_t FrameValues::RowSetAddress(Api::FrameRowSetId a_pool) const
	{
		const auto* target = RowSetTarget(impl->targets, a_pool);
		return target ? target->address : 0;
	}

	RenderGraph::BufferRef FrameValues::RowSetRef(Api::FrameRowSetId a_pool) const
	{
		const auto* target = RowSetTarget(impl->targets, a_pool);
		if (!target)
			return {};
		// The writer's declaration checks this ref against the version it bound.
		if (a_pool.index < impl->poolRefLatches.size())
			impl->poolRefLatches[a_pool.index]->Set(target->ref);
		return target->ref;
	}

	std::uint64_t FrameValues::RowSetRows(Api::FrameRowSetId a_pool) const
	{
		const auto* target = RowSetTarget(impl->targets, a_pool);
		return target ? target->units : 0;
	}

	bool FrameValues::Scattered(std::size_t a_buffer)
	{
		const auto pools = Extensions::RegisteredRowSets();
		return a_buffer < kFrameValueBuffers || (a_buffer - kFrameValueBuffers < pools.size() && !pools[a_buffer - kFrameValueBuffers].gpuWritten);
	}

	bool FrameValues::Available() const { return RenderGraphRuntime::Get().Host() && RenderGraphRuntime::Get().FrameWaitTimeline(); }
}
