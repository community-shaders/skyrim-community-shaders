// The render thread's Kick and the frame value producers it dispatches onto the preparation pool, one at a time.

#include "SceneRenderer/Gpu/FrameValuesImpl.h"
#include "Snapshot/Holders.h"
#include "Utils/ThreadSide.h"

namespace SceneRenderer
{
	namespace
	{
		// Row-major 3x4, as the shaders read a transform.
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

		// A listed root's bound for the sun entry test, or an unbounded sphere.
		void StoreListedRoot(const RE::NiAVObject* a_node, float (&a_out)[4])
		{
			if (a_node && a_node->worldBound.radius >= 0.0f) {
				const auto& bound = a_node->worldBound;
				a_out[0] = bound.center.x;
				a_out[1] = bound.center.y;
				a_out[2] = bound.center.z;
				a_out[3] = bound.radius;
			} else {
				a_out[0] = a_out[1] = a_out[2] = 0.0f;
				a_out[3] = std::numeric_limits<float>::max();
			}
		}

		void StoreFadeNode(const RE::NiAVObject& a_geometry, const RE::BSShaderProperty* a_property, float (&a_out)[4])
		{
			const auto node = LodFadeNodeOf(a_geometry, a_property);
			std::memcpy(a_out, node.data(), sizeof(a_out));
		}

		/** @brief a_geometry's depth-first index among a_node's geometries (null slots skipped); false if not found. */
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

		// What an object's parent chain holds: its nearest BSOrderedNode and whether a given fade node is an ancestor.
		// A property's fade node is a plain pointer that may be gone, so only a node on the live chain is read. Call inside a copy group member.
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
			// A fading part (hint 9) draws with its root's parts as one group at the fade node's centre, last child first.
			// This matches the engine (FUN_1414b2330). Sorting by each part's own bound drew a faded head as a dark mask over the hair.
			const auto* property = data.shaderProperty.get();
			const auto* fadeNode = Engine::Lifetime::FadeNodeOf(a_geometry, property);
			const auto ancestors = AncestorsOf(a_geometry, fadeNode);
			const RE::NiNode* fading = nullptr;
			if (ancestors.fadeNode && const_cast<RE::BSFadeNode*>(fadeNode)->GetRuntimeData().currentFade < 1.0f)
				fading = ancestors.fadeNode;
			if (!blended && !fading)
				return;
			const RE::NiNode* ordered = ancestors.ordered;
			if (!ordered)
				ordered = fading;
			std::uint32_t index = 0;
			if (!ordered || !OrdinalUnder(*ordered, a_geometry, index))
				return;
			if (ordered == fading)
				index = 0xFFFFu - (std::min)(index, 0xFFFEu);
			const auto& bound = ordered->worldBound;
			a_out[0] = bound.center.x;
			a_out[1] = bound.center.y;
			a_out[2] = bound.center.z;
			a_out[3] = std::bit_cast<float>(index + 1);
		}
	}

	namespace
	{
		/** @brief SampleRow's transform half: world, previousWorld and bound. Returns the turn of a geometry under billboards. */
		PlacementRows::Turn SampleTransformHalf(const RE::BSGeometry& a_geometry, BindlessPlacement& a_out)
		{
			StoreTransform(a_geometry.world, a_out.world);
			// Render flag 0x10 means the previous transform is the current one (SetupGeometry).
			if (GeometryPort::kMainPassRenderFlags & 0x10)
				std::memcpy(a_out.previousWorld, a_out.world, sizeof(a_out.world));
			else
				StoreTransform(DrawnPreviousWorld(a_geometry), a_out.previousWorld);
			a_out.bound[0] = a_geometry.worldBound.center.x;
			a_out.bound[1] = a_geometry.worldBound.center.y;
			a_out.bound[2] = a_geometry.worldBound.center.z;
			a_out.bound[3] = a_geometry.worldBound.radius;
			return PlacementRows::SampleTurn(a_geometry, a_out);
		}

		/** @brief SampleRow's other half: the sun entry, the fade node and the forward sort. */
		void SampleOtherHalf(const RE::BSGeometry& a_geometry, const RE::NiAVObject* a_listedRoot, const RE::BSShaderProperty* a_fadeProperty, BindlessPlacement& a_out)
		{
			StoreListedRoot(a_listedRoot, a_out.sunEntry);
			StoreFadeNode(a_geometry, a_fadeProperty, a_out.lodFadeNode);
			StoreForwardSort(a_geometry, a_out.forwardSort);
		}

		/** @brief WriterPublish's transform half sampler for the actor family's publishes, on the writer's thread. */
		PlacementRows::Turn SampleTransformPublished(const RE::BSGeometry& a_geometry, BindlessPlacement& a_row, bool& a_moving, bool& a_drawnIsWorld)
		{
			auto turn = SampleTransformHalf(a_geometry, a_row);
			const auto& previous = DrawnPreviousWorld(a_geometry);
			a_drawnIsWorld = &previous == &a_geometry.world;
			// The engine's culls write the worlds below a billboard, so they say nothing of its motion.
			a_moving = !turn && std::memcmp(&a_geometry.world, &previous, sizeof(RE::NiTransform)) != 0;
			return turn;
		}
	}

	PlacementRows::Turn FrameValues::SampleRow(const RE::BSGeometry& a_geometry, const RE::NiAVObject* a_listedRoot, const RE::BSShaderProperty* a_fadeProperty,
		BindlessPlacement& a_out)
	{
		auto turn = SampleTransformHalf(a_geometry, a_out);
		SampleOtherHalf(a_geometry, a_listedRoot, a_fadeProperty, a_out);
		return turn;
	}

	bool FrameValues::SampleSlot(const SceneTables& a_tables, std::uint32_t a_slot, BindlessPlacement& a_out)
	{
		const auto* geometry = a_slot < a_tables.objectGeometry.size() ? a_tables.objectGeometry[a_slot] : nullptr;
		if (!geometry)
			return false;
		const RE::BSShaderProperty* fadeProperty = a_tables.IsLayer(a_slot) ? LayerPropertyOf(*geometry) : geometry->GetGeometryRuntimeData().shaderProperty.get();
		// The engine holds no row to compare with under a billboard: its worlds there are the last cull's.
		return !SampleRow(*geometry, a_slot < a_tables.listedRoot.size() ? a_tables.listedRoot[a_slot] : nullptr, fadeProperty, a_out);
	}

	FrameValues::Impl::Impl()
	{
		MakeRegistered();
		WriterPublish::SetTransformSampler(&SampleTransformPublished);
		ScenePublish::SetPlacementSampler(&SampleTransformPublished);
	}

	void FrameValues::Impl::WaitTurn(std::uint64_t a_chain)
	{
		// One job at a time, in kick order. Each builds on the rows the previous one left, and upload signals rise monotonically.
		auto finished = chainDone.load(std::memory_order_acquire);
		if (finished + 1 >= a_chain)
			return;
		ThreadSide::RefuseRenderWait("the frame values jobs kicked before");
		for (; finished + 1 < a_chain; finished = chainDone.load(std::memory_order_acquire))
			chainDone.wait(finished, std::memory_order_acquire);
	}

	void FrameValues::Impl::EndTurn(std::uint64_t a_chain)
	{
		chainDone.store(a_chain, std::memory_order_release);
		chainDone.notify_all();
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
		H::Register({ .name = "DCLF.FrameValues.Plans", .bound = H::Bound::World, .side = H::Side::Game,
			.count = [] {
				const auto& s = *Get().impl;
				return H::Count{ .items = s.plans.size() + s.unsampled.size() + (s.plan ? 1u : 0u) + s.rootViewMovers.size() };
			},
			.holds = "a placement plan a sampling job reads (its engine references), or a root view mover", .end = endWorld, .order = H::EndOrder::FrameValues });
		H::Register({ .name = "DCLF.FrameValues.ChainHeld", .bound = H::Bound::World, .side = H::Side::Any,
			.count = [] { return H::Count{ .items = Get().impl->chainHeld.load(std::memory_order_relaxed) }; },
			.holds = "a kept mover or root, a written slot or item, or a settling item, as the chain's last turn left them", .end = endWorld, .order = H::EndOrder::FrameValues });
		return true;
	}

	namespace
	{
		[[maybe_unused]] const bool g_frameValuesHolders = FrameValues::RegisterHolders();
	}

	void FrameValues::Impl::FrameStartRegistered(const std::shared_ptr<const FrameGlobals>& a_globals, bool a_perRender)
	{
		const Api::FrameRowSetFrameStart start{ a_globals };
		const auto& building = Snapshot::Building();
		const auto id = StallProbe::On() && building ? building->id : 0;
		for (const auto& entry : Extensions::RegisteredRowSets())
			if (entry.frameStart && entry.perRender == a_perRender) {
				const auto begin = id ? StallProbe::ClockNs() : 0;
				entry.frameStart(start);
				if (id)
					StallProbe::OnGroupPart(StallProbe::GroupPart::KickStep, begin, StallProbe::ClockNs(), id, 100, 0, entry.name.c_str());
			}
	}

	void FrameValues::Impl::ApplyRootViewPlans(const std::vector<std::shared_ptr<const Plan>>& a_plans)
	{
		for (const auto& applied : a_plans) {
			if (!applied)
				continue;
			auto release = [](Plan::Item& a_item) {
				ReleaseLater(a_item.geometry);
				ReleaseLater(a_item.listedRoot);
			};
			if (applied->reset) {
				for (auto& [geometry, item] : rootViewMovers)
					release(item);
				rootViewMovers.clear();
			}
			for (const void* geometry : applied->moversLeft)
				if (const auto it = rootViewMovers.find(geometry); it != rootViewMovers.end()) {
					release(it->second);
					rootViewMovers.erase(it);
				}
			for (const auto& item : applied->movers) {
				if (!item.geometry)
					continue;
				const auto it = rootViewMovers.find(item.geometry.get());
				if (it != rootViewMovers.end()) {
					release(it->second);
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
				++planSerial;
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
			if (registered[i].entry->perRender != a_perRender)
				continue;
			a_job.registered[i].input = registered[i].entry->kick(kick).input;
		}
	}

	void FrameValues::Impl::SampleRootViews(const std::vector<std::shared_ptr<const Plan>>& a_plans, const SetSnapshot& a_claims, std::vector<RootViewSample>& a_out)
	{
		// First person's write point: the main thread updates the first-person skeleton and nothing else writes it, so its rows and
		// palettes are read here, on that thread, after its update and before Main::Draw moves the skeleton.
		const Engine::LiveReads::HookScope hook;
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
				SkinPartitionWatch::NoteHolder(&geometry, a_item.skinPartition);
			const float* current = nullptr;
			const float* previous = nullptr;
			if (!SceneRenderer::SkinPalettes::Sample(geometry, a_item.boneRows, current, previous))
				return;
			const auto* currentRows = reinterpret_cast<const PaletteRow*>(current);
			const auto* previousRows = reinterpret_cast<const PaletteRow*>(previous);
			sample.current.assign(currentRows, currentRows + a_item.boneRows);
			sample.previous.assign(previousRows, previousRows + a_item.boneRows);
			// Its bones' pivots for the blend, shared from the last sample's while the skin's bind is the same.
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
		const Engine::LiveReads::HookScope hook;
		ankerl::unordered_dense::map<const void*, std::shared_ptr<const std::array<std::byte, kDeriveNodeBytes>>> copies;
		for (auto& item : a_shading) {
			auto* property = item.property.get();
			if (!property || !item.geometry || Extensions::PortOfRtti(property->GetRTTI()) || !Extensions::DerivesShading(property->flags.underlying()))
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
		// The frame values' input point is a main-thread write point: the skins the sampling jobs named are read here.
		SkinPartitionWatch::CheckHolders();
		MaterialWrites::ReadAfterSetters();
		return views;
	}

	std::uint64_t FrameValues::KickSample(std::vector<std::shared_ptr<const PlacementPlan>> a_plans, std::vector<ShadingItem> a_shading,
		std::vector<ShadingFieldValue> a_fieldValues, std::shared_ptr<const FrameGlobals> a_globals, std::shared_ptr<RootViews> a_rootViews)
	{
		auto& s = *impl;
		const auto& kickBuilding = Snapshot::Building();
		const StallProbe::GroupPartScope kickPart(StallProbe::GroupPart::Kick, kickBuilding ? kickBuilding->id : 0);
		const auto kickId = kickBuilding ? kickBuilding->id : 0;
		std::optional<StallProbe::GroupPartScope> kickStep(std::in_place, StallProbe::GroupPart::KickStep, kickId);
		TracyCZoneN(kStart, "CS.DCLF.FV.K.FrameStartRegistered", true);
		// Runs whether or not the ticket has a sampling job. The game-side row sets' frame starts come first: their kicks take what they read.
		Impl::FrameStartRegistered(a_globals, false);
		TracyCZoneEnd(kStart);
		// The perRender row sets' frame starts feed only the renders' uploads, so they run after the sampling job is dispatched: the copy
		// group's start does not wait for them (texture transforms read every installed entry, which is slow).
		struct PerRenderFrameStarts
		{
			const std::shared_ptr<const FrameGlobals>& globals;
			~PerRenderFrameStarts()
			{
				DCLF_ZONE("CS.DCLF.FV.K.FrameStartPerRender");
				Impl::FrameStartRegistered(globals, true);
			}
		} perRenderFrameStarts{ a_globals };
		kickStep.emplace(StallProbe::GroupPart::KickStep, kickId);
		kickStep->Values(1);
		TracyCZoneN(kPlans, "CS.DCLF.FV.K.Plans", true);
		// Untaken items first since they are older, then this ticket's.
		s.unsampledShading.insert(s.unsampledShading.end(), std::make_move_iterator(a_shading.begin()), std::make_move_iterator(a_shading.end()));
		s.unsampledFieldValues.insert(s.unsampledFieldValues.end(), a_fieldValues.begin(), a_fieldValues.end());
		s.QueuePlans(a_plans);
		TracyCZoneEnd(kPlans);
		// Startup tickets come before the upload queue exists, so their inputs wait for the first sampling job.
		if (!Available())
			return s.sampleSeq;
		TracyCZoneN(kJob, "CS.DCLF.FV.K.SampleJob", true);
		// Plans hold engine references, so they are released here, in the game half, once their job is done.
		const auto sampled = s.sampledSeq.load(std::memory_order_acquire);
		while (!s.plans.empty() && s.plans.front().first <= sampled)
			s.plans.pop_front();
		static const Plan kEmpty{};
		const std::uint64_t seq = ++s.sampleSeq;
		s.sampleKicked.store(seq, std::memory_order_release);
		Impl::Job job;
		job.seq = seq;
		job.plan = s.plan ? s.plan.get() : &kEmpty;
		job.planSerial = s.plan ? s.planSerial : 0;
		// Held until the job is done.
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
		job.mainOnly = Simulation::Lane::MainOnlyPass();
		job.npcGeneration = job.mainOnly ? Simulation::NpcGeneration() : Snapshot::LaneStep{};
		job.sim = kickBuilding ? kickBuilding->sim : nullptr;
		// The presentation blend's sample times: Main records at the snapshot's capture, Lane records at their step's lane time. None while
		// the snapshot has Motion Interpolation off. The snapshot's first-person anchor is taken either way: first-person members are
		// placed at the drawn first-person eye relative to it.
		const auto* sample = kickBuilding ? &Snapshot::GameCameraAccess::Sample(*kickBuilding) : nullptr;
		if (sample && sample->valid) {
			const auto& view = sample->view;
			job.times.camera = Impl::BlendCameraOf(view.rotation, sample->hasFirstPersonEye ? sample->firstPersonEye : view.position);
			job.times.haveCamera = true;
		}
		if (kickBuilding && kickBuilding->motionInterp) {
			namespace Presentation = Snapshot::PresentationClock;
			if (sample->valid && sample->timeNs)
				job.times.clock[static_cast<std::size_t>(Presentation::Clock::Main)] = Presentation::MainTime(*kickBuilding);
			if (job.sim)
				job.times.clock[static_cast<std::size_t>(Presentation::Clock::Lane)] = Presentation::LaneTime(*job.sim);
		}
		// Before the job takes its place on the chain, so an upload kicked after it sees the slots.
		for (auto held = s.shadingSlots.load(std::memory_order_relaxed);
			job.shadingSlots > held && !s.shadingSlots.compare_exchange_weak(held, job.shadingSlots, std::memory_order_acq_rel);) {}
		TracyCZoneEnd(kJob);
		kickStep.emplace(StallProbe::GroupPart::KickStep, kickId);
		kickStep->Values(2);
		TracyCZoneN(kReg, "CS.DCLF.FV.K.KickRegistered", true);
		s.KickRegistered(job, a_globals.get(), false);
		TracyCZoneEnd(kReg);
		kickStep.emplace(StallProbe::GroupPart::KickStep, kickId);
		kickStep->Values(3);
		TracyCZoneN(kRoot, "CS.DCLF.FV.K.PaletteKicksAndRootViews", true);
		for (std::size_t c = 0; c < job.paletteInputs.size(); ++c)
			if (const auto* entry = Extensions::PaletteRows(static_cast<Api::FrameValueItemClass>(c + 1)); entry && entry->contribution.kick)
				entry->contribution.kick({ seq, job.paletteInputs[c] });
		// The first-person members the game half sampled before Main::Draw's first-person shift (FUN_1414cb020).
		if (a_rootViews)
			job.rootViewSamples = std::move(a_rootViews->samples);
		TracyCZoneEnd(kRoot);
		if (s.plan)
			s.plans.emplace_back(seq, s.plan);
		kickStep.emplace(StallProbe::GroupPart::KickStep, kickId);
		kickStep->Values(4);
		DCLF_ZONE("CS.DCLF.FV.K.DispatchSample");
		// The stall probe's movement table: the rows this job reads belong to the snapshot being built.
		const auto& building = Snapshot::Building();
		const std::uint64_t snapshotId = StallProbe::On() && building ? building->id : 0;
		auto pending = std::make_shared<Impl::PendingSample>();
		pending->job = std::move(job);
		pending->snapshotId = snapshotId;
		// Its place in kick order first, then its two conditions, which may already hold: the job's scene table and the copy group's start.
		s.chain.PushSampling(seq, [&s, pending](std::uint64_t a_chain) {
			pending->job.chain = a_chain;
			if (pending->snapshotId)
				pending->dispatchNs = StallProbe::ClockNs();
			// RunSample ends the member once the engine reads are done; the release here covers a job that never reached them.
			if (!::RenderGraph::Frame::SharedExecutor().DispatchFrameCritical(SceneScheduler::Scope(), "frame values sampling", [&s, pending](const auto&) {
					s.RunPendingSample(*pending);
					pending->member.Release();
				}))
				::RenderGraph::Fatal("Drawcall Limit Fix", "the frame values' sampling was refused by DCLF's executor");
		});
		const auto meet = [&s, seq](ValuesChain::Condition a_condition) {
			if (!s.chain.Meet(seq, a_condition))
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the frame values' sampling job {} is not on the chain when its conditions are met", seq));
		};
		// After the plans were adopted: what they name is in the table.
		if (const auto table = ScenePublish::SendCut())
			table->WhenMade([pending, meet](const std::shared_ptr<const ScenePublish::SceneTable>& a_table) {
				pending->job.scene = a_table;
				meet(ValuesChain::Condition::Table);
			});
		else
			meet(ValuesChain::Condition::Table);
		const bool joined = Snapshot::CopyGroup::Join([pending, meet](Snapshot::CopyGroup::Member a_member) {
			pending->member = std::move(a_member);
			meet(ValuesChain::Condition::Group);
		});
		if (!joined)
			::RenderGraph::Fatal("Drawcall Limit Fix", "the frame values' sampling was kicked while no copy group collected (the game half opens one first)");
		return seq;
	}

	std::uint64_t FrameValues::NextSample() const
	{
		return impl->sampleSeq + 1;
	}

	std::uint64_t FrameValues::SettledSample() const
	{
		return impl->settledSample.load(std::memory_order_acquire);
	}

	void FrameValues::LeaveWorld()
	{
		auto& s = *impl;
		// A plan's job reads it until the job is done, so only the plans of jobs that are done go now. The rest, and the newest plan and
		// those no job took yet, which a new world's first plan replaces, go with the world-end job below: it runs after those jobs on
		// the chain. No kick comes before the next world's to let go of them, and the newest plan names every geometry of the world.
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
		s.plan.reset();
		for (auto& [geometry, item] : s.rootViewMovers) {
			ReleaseLater(item.geometry);
			ReleaseLater(item.listedRoot);
		}
		s.rootViewMovers.clear();
		// Without the upload queue no sampling job ran, so nothing was kept and no job reads the plans. Plans hold engine references, so
		// they go to the engine releases, let go on the main thread.
		if (!Available()) {
			EngineReleases::PushOwner(std::move(unfinished));
			return;
		}
		const std::uint64_t seq = ++s.sampleSeq;
		s.sampleKicked.store(seq, std::memory_order_release);
		s.chain.PushSampling(seq, [&s, seq, unfinished = std::move(unfinished)](std::uint64_t a_chain) mutable {
			if (!::RenderGraph::Frame::SharedExecutor().DispatchFrameCritical(SceneScheduler::Scope(), "frame values world end", [&s, seq, a_chain, unfinished = std::move(unfinished)](const auto&) mutable {
					s.WaitTurn(a_chain);
					s.ClearKept();
					s.ClearWrittenSlots();
					s.HandKeptSet();
					EngineReleases::PushOwner(std::move(unfinished));
					s.MarkSampled(seq);
					s.EndTurn(a_chain);
				}))
				::RenderGraph::Fatal("Drawcall Limit Fix", "the frame values' world end was refused by DCLF's executor");
		});
		// It reads no scene table and no engine memory.
		if (!s.chain.Meet(seq, ValuesChain::Condition::Group) || !s.chain.Meet(seq, ValuesChain::Condition::Table))
			::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the frame values' world end {} is not on the chain", seq));
	}

	bool FrameValues::Kick(std::shared_ptr<const FrameGlobals> a_globals, std::uint64_t a_ticketSample)
	{
		auto& s = *impl;
		s.kicked = false;
		TracyCZoneN(kBind, "CS.DCLF.FV.K.BindAndRetire", true);
		s.RetireFieldOwners();
		// Whether an epoch took the last kick's scatter, which tells its upload's successor what the versions hold.
		const bool lastScattered = s.scatterHeader && s.scatterTaken;
		s.scatterHeader.reset();
		s.scatterTaken = false;
		s.late.active = false;
		TracyCZoneEnd(kBind);
		auto* host = RenderGraphRuntime::Get().Host();
		auto timeline = RenderGraphRuntime::Get().FrameWaitTimeline();
		if (!host || !timeline) {
			if (host)
				host->SetFrameWaitValue(0);
			// With no backing leased, no index can name a backing the pool may release. The versions are the set's.
			s.late.plan = nullptr;
			frameIndex = paletteIndex = shadingIndex = 0;
			std::fill(s.registeredIndex.begin(), s.registeredIndex.end(), 0u);
			s.targets.clear();
			if (!s.unavailableLogged && s.seq) {
				s.unavailableLogged = true;
				logger::error("[DCLF] frame values unavailable ({}): DCLF's draws have no placements", !host ? "no render graph" : "no frame wait timeline");
			}
			return false;
		}
		TracyCZoneN(kJob, "CS.DCLF.FV.K.Job", true);
		const std::uint64_t seq = ++s.seq;
		s.kickedSeq.store(seq, std::memory_order_release);
		Impl::Job job;
		if (StallProbe::On()) {
			StallProbe::OnValuesKick(seq);
			job.kickNs = StallProbe::ClockNs();
		}
		job.upload = true;
		job.seq = seq;
		// Its shading slots were raised by every sampling job kicked before it. Its chain place comes at its dispatch.
		job.fieldResources = s.frameFieldOwners = std::make_shared<Impl::ResourceOwners>();
		job.shadingSlots = s.shadingSlots.load(std::memory_order_acquire);
		job.globals = a_globals;
		job.ticketSample = a_ticketSample;
		// The render's presentation values. The frame camera's take starts the render's presentation clocks, so make sure it ran.
		if (Snapshot::PresentationClock::Available() && Snapshot::FrameCamera::Owned()) {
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
		// The camera the render draws with faces the held class blocks (late look and the presentation blend move it off the game's).
		if (Snapshot::FrameCamera::Owned())
			if (const auto& drawnCamera = Snapshot::FrameCamera::View(); drawnCamera.valid) {
				for (int i = 0; i < 3; ++i)
					for (int j = 0; j < 3; ++j)
						job.drawnCamera.rotation[i * 3 + j] = drawnCamera.rotation.entry[i][j];
				job.drawnCamera.eye[0] = drawnCamera.position.x;
				job.drawnCamera.eye[1] = drawnCamera.position.y;
				job.drawnCamera.eye[2] = drawnCamera.position.z;
				job.drawnCamera.valid = true;
			}
		job.viewBatches = viewBatches;
		job.forwardRows = std::exchange(forwardRows, nullptr);
		job.lastScattered = lastScattered;
		job.changesReady = s.changesReady = s.changesWanted ? std::make_shared<OnceGate>() : nullptr;
		// The adopted set's versions, which the frame's draws read and the job writes. Adoption came at the frame's Begin.
		s.targets.assign(kFrameValueBuffers + s.registeredCount, {});
		IndirectDraws::Get().AdoptedFrameValues(s.targets);
		job.targets = s.targets;
		// The upload's staging, made here: the scatter's batch is submitted waiting for the job's signal, and the GPU can read memory
		// made after a submission only in later ones (FrameArena). The header has the targets now, the chunk count once the job wrote
		// the table and rows. Zero chunks copy nothing. The latch keeps the region for the run that takes it.
		s.ReserveStaging(job);
		s.scatterHeader = job.header;
		TracyCZoneEnd(kJob);
		TracyCZoneN(kReg, "CS.DCLF.FV.K.KickRegistered", true);
		s.KickRegistered(job, a_globals.get(), true);
		TracyCZoneEnd(kReg);
		TracyCZoneN(kLease, "CS.DCLF.FV.K.LatePoses", true);
		// The late twins are always in the set. A frame with a plan writes them and draws from them after the depth commit.
		s.late.active = s.late.plan && s.targets[static_cast<std::size_t>(FrameValueBuffer::PlacementsLate)].srvIndex &&
		                s.targets[static_cast<std::size_t>(FrameValueBuffer::PalettesLate)].srvIndex;
		job.latePlan = s.late.active ? std::move(s.late.plan) : nullptr;
		s.late.plan = nullptr;
		TracyCZoneEnd(kLease);
		job.timeline = std::move(timeline);
		DCLF_ZONE("CS.DCLF.FV.K.Dispatch");
		frameIndex = s.targets[static_cast<std::size_t>(FrameValueBuffer::Placements)].srvIndex;
		paletteIndex = s.targets[static_cast<std::size_t>(FrameValueBuffer::Palettes)].srvIndex;
		shadingIndex = s.targets[static_cast<std::size_t>(FrameValueBuffer::Shading)].srvIndex;
		for (std::size_t i = 0; i < s.registeredIndex.size(); ++i)
			s.registeredIndex[i] = s.targets[kFrameValueBuffers + i].srvIndex;
		// Batches submitted from here wait for the frame's values. The upload job always signals.
		host->SetFrameWaitValue(seq);
		s.kicked = true;
		// A present may wait only for work whose signal is already submitted, and the job signals from the CPU. So the submission thread
		// lets the job finish before it presents the frame that waits for it. Guest mode presents through DXVK.
		if (::RenderGraph::Engine::Native::Active()) {
			RenderGraphRuntime::Get().WaitBeforePresent([signal = job.timeline, seq] {
				if ((*signal)->GetCompletedValue() >= seq)
					return;
				DCLF_ZONE("CS.DCLF.FrameValues.PresentWaitsSignal");
				(void)(*signal)->HostWait(seq);
			});
		}
		// From here the job is certain to run, since its dispatch cannot fail quietly.
		job.cullPromise = Direct::TakeCullPromise();
		auto upload = std::make_shared<Impl::Job>(std::move(job));
		s.chain.PushUpload(a_ticketSample, [&s, upload](std::uint64_t a_chain) {
			upload->chain = a_chain;
			if (upload->kickNs)
				upload->dispatchNs = StallProbe::ClockNs();
			if (!::RenderGraph::Frame::SharedExecutor().DispatchFrameCritical(SceneScheduler::Scope(), "frame values", [&s, upload](const auto&) {
					s.RunUpload(*upload);
				}))
				::RenderGraph::Fatal("Drawcall Limit Fix", "the frame values' producer was refused by DCLF's executor");
		});
		return true;
	}

	void FrameValues::SetLatePoses(std::shared_ptr<const LatePoses::FramePlan> a_plan)
	{
		impl->late.plan = std::move(a_plan);
	}

	void FrameValues::UseLatePoses()
	{
		auto& s = *impl;
		if (!s.kicked || !s.late.active)
			return;
		frameIndex = s.targets[static_cast<std::size_t>(FrameValueBuffer::PlacementsLate)].srvIndex;
		paletteIndex = s.targets[static_cast<std::size_t>(FrameValueBuffer::PalettesLate)].srvIndex;
	}

	void FrameValues::SetBuffers(FrameValueBuffers a_buffers)
	{
		const std::lock_guard lock(impl->setBuffersLock);
		impl->setBuffers = std::move(a_buffers);
	}

	FrameValueBuffers FrameValues::Buffers() const
	{
		const std::lock_guard lock(impl->setBuffersLock);
		return impl->setBuffers;
	}

	std::shared_ptr<const org::LatchBlock> FrameValues::ScatterLatch()
	{
		std::call_once(impl->scatterLatchMade, [this] { impl->scatterLatch = org::LatchBlock::Create("cs.dclf.frame-values.scatter", FrameValuesScatter::kLatchBytes); });
		return impl->scatterLatch;
	}

	void FrameValues::LatchScatter(const org::RunRef& a_run)
	{
		auto& s = *impl;
		if (!s.kicked || !s.scatterHeader || s.scatterTaken) {
			// A run that skips the scatter reads a zero latch. The block is cleared before each submission, so this write only
			// makes the skip explicit. A header named here after its chunk took other staging would be read as targets.
			if (const auto latch = ScatterLatch()) {
				constexpr std::uint32_t kNone[2]{};
				latch->Write(a_run, 0, std::as_bytes(std::span(kNone)));
			}
			return;
		}
		const auto latch = ScatterLatch();
		if (!latch)
			return;
		const std::uint32_t words[2]{ s.scatterHeader->srvIndex, static_cast<std::uint32_t>(s.scatterHeader->offset) };
		latch->Write(a_run, 0, std::as_bytes(std::span(words)), s.scatterHeader);
		s.scatterTaken = true;
	}

	bool FrameValues::ScatterTaken() const
	{
		return impl->scatterTaken;
	}

	void FrameValues::ReturnScatter()
	{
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
		// The scene set's buffers, with the late twins a pass may read after the depth commit.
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

	rhi::TimelinePoint FrameValues::FrameWaitPoint() const
	{
		auto* host = RenderGraphRuntime::Get().Host();
		const auto timeline = RenderGraphRuntime::Get().FrameWaitTimeline();
		const std::uint64_t value = host && impl->kicked ? host->FrameWaitValue() : 0;
		if (!value || !timeline || !*timeline)
			return {};
		return { (*timeline)->GetHandle(), value };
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
			// The stand-in is what declarations resolve to. The one version it ever has is never read.
			s.frameWaitBuffer = org::VersionedBuffer::CreateLateBound(make("cs.dclf.frame-values.wait.stand-in"), org::VersionedBuffer::LateReady::FrameWait);
			(void)s.frameWaitBuffer->PublishLate(make("cs.dclf.frame-values.wait"));
		});
		return s.frameWaitBuffer;
	}

	void FrameValues::EndFrame()
	{
		auto& s = *impl;
		if (!s.kicked)
			return;
		s.kicked = false;
		// The render is done reading its rows. A job still running keeps them; the next one replaces them after the next Kick.
		if (s.done.load(std::memory_order_acquire) >= s.seq) {
			s.renderRows.reset();
			s.renderPalettes.reset();
			s.renderShading.reset();
			s.renderNewest.reset();
			s.drawnChanges.rows = nullptr;
		}
		s.RetireFieldOwners();
	}

	const org::async::KeptChunks<BindlessPlacement>* FrameValues::RowsIfDone() const
	{
		auto& s = *impl;
		if (!s.seq || s.done.load(std::memory_order_acquire) < s.seq)
			return nullptr;
		return s.renderRows.get();
	}

	org::async::KeptElements<BindlessPlacement> FrameValues::SharedRowsIfDone() const { return RowsIfDone() ? impl->renderRows : nullptr; }

	const float* FrameValues::NewestWorld(std::uint32_t a_slot) const
	{
		auto& s = *impl;
		s.newestWanted.store(true, std::memory_order_relaxed);
		if (!s.seq || s.done.load(std::memory_order_acquire) < s.seq || !s.renderNewest)
			return nullptr;
		const auto it = s.renderNewest->worlds.find(a_slot);
		return it != s.renderNewest->worlds.end() ? it->second.data() : nullptr;
	}

	const org::async::KeptChunks<FrameValues::PaletteRow>* FrameValues::PalettesIfDone() const
	{
		auto& s = *impl;
		if (!s.seq || s.done.load(std::memory_order_acquire) < s.seq)
			return nullptr;
		return s.renderPalettes.get();
	}

	const org::async::KeptChunks<BindlessShading>* FrameValues::ShadingIfDone() const
	{
		auto& s = *impl;
		if (!s.seq || s.done.load(std::memory_order_acquire) < s.seq)
			return nullptr;
		return s.renderShading.get();
	}

	FrameValues::Counters FrameValues::TakeCounters()
	{
		auto& s = *impl;
		Counters c;
		c.frames = s.frames.exchange(0);
		if (!c.frames)
			return c;
		c.sampled = s.sampled.exchange(0);
		c.settled = s.settled.exchange(0);
		c.seeded = s.seeded.exchange(0);
		c.rowsChanged = s.rowsChanged.exchange(0);
		c.skins = s.skins.exchange(0);
		c.paletteRowsChanged = s.paletteRowsChanged.exchange(0);
		c.shadingSampled = s.shadingSampled.exchange(0);
		c.shadingChanged = s.shadingChanged.exchange(0);
		c.wetnessChanged = s.wetnessChanged.exchange(0);
		c.runs = s.runs.exchange(0);
		c.bytes = s.bytes.exchange(0);
		c.sampleUs = s.sampleUs.exchange(0);
		c.uploadUs = s.uploadUs.exchange(0);
		c.maxTotalUs = s.maxTotalUs.exchange(0);
		c.unplannedSkins = s.unplannedSkins.exchange(0);
		c.waitingSkins = s.waitingSkins.exchange(0);
		c.failures = s.failures.exchange(0);
		c.plans = s.plansApplied.exchange(0);
		c.planResets = s.planResets.exchange(0);
		c.planItems = s.planItems.exchange(0);
		c.movers = s.movers.exchange(0);
		c.moversDue = s.moversDue.exchange(0);
		c.roots = s.roots.exchange(0);
		c.rootsDue = s.rootsDue.exchange(0);
		c.moveKeys = s.moveKeys.exchange(0);
		c.moveNodes = s.moveNodes.exchange(0);
		c.npcSettlesSkipped = s.npcSettlesSkipped.exchange(0);
		c.tableWaits = s.chain.TakeTableWaits();
		c.stillRows = s.stillRows.exchange(0);
		c.stillBlocks = s.stillBlocks.exchange(0);
		c.staleBlocks = s.staleBlocks.exchange(0);
		c.aheadUploads = s.aheadUploads.exchange(0);
		c.heldBack = s.heldBack.exchange(0);
		c.fieldsHeld = s.fieldsHeld.exchange(0);
		c.rowsPastVersion = s.rowsPastVersion.exchange(0);
		c.blendRows = s.blendRows.exchange(0);
		c.blendBlocks = s.blendBlocks.exchange(0);
		c.blendMade = s.blendMade.exchange(0);
		c.blendBreaks = s.blendBreaks.exchange(0);
		c.blendUs = s.blendUs.exchange(0);
		c.turnRows = s.turnRows.exchange(0);
		c.turnComputed = s.turnComputed.exchange(0);
		c.turnUs = s.turnUs.exchange(0);
		c.turnMaxUs = s.turnMaxUs.exchange(0);
		c.heldExpanded = s.heldExpanded.exchange(0);
		c.heldRows = s.heldExpandedRows.exchange(0);
		c.heldSkipped = s.heldSkipped.exchange(0);
		c.heldRepeats = s.heldRepeats.exchange(0);
		c.heldUs = s.heldUs.exchange(0);
		c.stagingReserved = s.stagingReserved.exchange(0);
		c.stagingWriteUs = s.stagingWriteUs.exchange(0);
		c.wholeResends = s.wholeResends.exchange(0);
		c.overflowUploads = s.overflowUploads.exchange(0);
		c.fullReservations = s.fullReservations.exchange(0);
		c.overflowBytes = s.overflowSize.load(std::memory_order_relaxed);
		return c;
	}

	std::uint32_t FrameValues::RowSetIndex(Api::FrameRowSetId a_pool) const
	{
		const auto& indices = impl->registeredIndex;
		return a_pool.index < indices.size() ? indices[a_pool.index] : 0u;
	}

	namespace
	{
		/** @brief The kicked frame's version of a_pool. Kick sets the targets before it kicks the pools, which may read them. */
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

	bool FrameValues::Available() const
	{
		return RenderGraphRuntime::Get().Host() && RenderGraphRuntime::Get().FrameWaitTimeline();
	}

	std::vector<FrameValues::BufferStats> FrameValues::TakeBufferStats()
	{
		auto& s = *impl;
		const std::size_t registered = s.registeredCount;
		std::vector<BufferStats> out(kBuiltInPools + registered);
		for (std::size_t part = 0; part < out.size(); ++part) {
			auto& sent = part < kBuiltInPools ? s.builtInSent[part] : s.registered[part - kBuiltInPools].sent;
			auto& stats = out[part];
			stats.name = part < kBuiltInPools ? Impl::kPartNames[part] : s.registered[part - kBuiltInPools].entry->name.c_str();
			stats.runs = sent.runs.exchange(0, std::memory_order_relaxed);
			stats.bytes = sent.bytes.exchange(0, std::memory_order_relaxed);
		}
		return out;
	}
}
