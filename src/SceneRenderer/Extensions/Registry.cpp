#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Api/MaterialWrites.h"
#include "SceneRenderer/Extensions/ClassifyInputs.h"
#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Extensions/CoordinatorComponents.h"
#include "SceneRenderer/Extensions/CullInputs.h"
#include "SceneRenderer/Extensions/DeferredRanges.h"
#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/MainRanges.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/Materials.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/PaletteRows.h"
#include "SceneRenderer/Extensions/ProgramFamilies.h"
#include "SceneRenderer/Extensions/Refuse.h"
#include "SceneRenderer/Extensions/ShadingFields.h"
#include "SceneRenderer/Extensions/ShadowViews.h"
#include "SceneRenderer/Extensions/TableFamilies.h"
#include "SceneRenderer/Extensions/ViewCommon.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Gpu/Pipelines/PulledSource.h"
#include "SceneRenderer/Render/Epochs/ScheduleExecutor.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Settings/Toggles.h"

#include <Render/Runtime/NullViews.h>

#include <algorithm>
#include <array>
#include <bit>
#include <vector>

namespace SceneRenderer::Extensions
{
	namespace
	{
		// Written only during InstallFeatures.
		struct Lists
		{
			std::vector<Api::FrameRowSet> pools;
			std::vector<Api::PayloadProduct> products;
			std::vector<SceneResourcesEntry> sceneResources;
			std::uint32_t sceneResourceInputs = 0;
			std::vector<Api::CommitHook> commitHooks;
			std::vector<Api::FrameBinding> frameBindings;
			std::vector<Api::ReportLines> reportLines;
			std::vector<Api::OwnedRootsObserver> ownedRootsObservers;
			std::vector<Api::EngineChannel> engineChannels;
			std::vector<Api::TableFamily> tableFamilies;
			std::vector<Api::CoordinatorComponent> coordinatorComponents;
			TechniqueEntries techniques{};
			// geometryType 0xFF means none.
			GeometryTypeContributions geometryTypeContributions{};
			EntryClassRules entryClassRules{};
			std::vector<Api::CategoryRootsContribution> categoryRoots;
			Api::UnheldRootsContribution unheldRoots{};
			std::vector<Api::GeometryClaimContribution> geometryClaims;
			std::vector<FrameGlobalsEntry> frameGlobals;
			std::uint32_t frameGlobalsFloats = 0;
			// A set's id is its index.
			std::vector<Api::ViewContribution> views;
			std::vector<Api::ViewWork> viewWork;
			std::array<Api::ViewRootContribution, kViewRoots> viewRoots{};
			std::vector<Api::CullHiddenSource> cullHiddenSources;
			// Here and below, a slot whose enum is Count or whose name is empty has no contribution.
			std::array<Api::OcclusionMapContribution, kOcclusionMaps> occlusionMaps{};
			std::array<Api::DrawFamilyContribution, kDrawFamilies> drawFamilies{};
			// Including the held groups' ranges.
			std::array<Api::MainRangeContribution, kMainRangeSlots> mainRanges{};
			std::vector<HeldGroupEntry> heldGroups;
			std::array<Api::DeferredRangeContribution, kDeferredRanges> deferredRanges{};
			ClassifyInputSamplers classifyInputs{};
			std::vector<Api::FrameData> frameData;
			std::array<Api::CullBinding, kCullBindingSlots> cullBindings{};
			// By palette rows class minus 1.
			std::array<Api::PaletteRowsContribution, Api::kPaletteRowsClasses> paletteRows{};
			std::vector<Api::ShadingFieldContribution> shadingFields;
			std::array<bool, kShadingRowFields> shadingFieldTaken{};
			// By kind.
			std::array<Api::MaterialPortContribution, kMaterialKinds> materialPorts{};
			std::array<Api::ProgramFamilyContribution, kProgramFamilies> programFamilies{};
			// Sorted by row at the end.
			std::vector<FrameConstantRowEntry> frameConstantRows;
			std::vector<Api::FrameTexture> frameTextures;
			std::array<std::uint8_t, kTextureRegisters> frameTextureIndices = [] {
				std::array<std::uint8_t, kTextureRegisters> indices{};
				indices.fill(kNoFrameTexture);
				return indices;
			}();
			std::array<org::runtime::NullViewKind, kTextureRegisters> frameNullKinds = [] {
				std::array<org::runtime::NullViewKind, kTextureRegisters> kinds{};
				for (const auto r : { kObjectBufferRegister, kExtrasBufferRegister, kPlacementBufferRegister, kPaletteBufferRegister, kShadingBufferRegister })
					kinds[r] = org::runtime::NullViewKind::StructuredBuffer;
				return kinds;
			}();
			std::vector<MaterialContributorEntry> materialContributors;
			std::uint32_t materialTextureRegisters = 0, materialWitnessWords = 0;
			LightingJoinRules lightingJoinRules;
			// Per shader stage, Core's and the declared ones.
			std::array<std::uint32_t, 2> perDrawMasks{ kCorePerDrawVS, kCorePerDrawPS };
			bool installed = false;
		};

		const MaterialContributorEntry* MaterialRegisterAt(const Lists& a_lists, std::uint32_t a_register)
		{
			for (const auto& contributor : a_lists.materialContributors)
				if (std::ranges::find(contributor.textureRegisters, a_register) != contributor.textureRegisters.end())
					return &contributor;
			return nullptr;
		}

		void AddMainRange(Lists& a_lists, std::string_view a_who, const Api::MainRangeContribution& a_range)
		{
			if (a_range.slot >= Api::MainRangeSlot::Count || a_range.name.empty() ||
				(a_range.depthPrepass && a_range.slot >= Api::MainRangeSlot::Appended0))
				Refuse("{} registered an incomplete main range", a_who);
			for (const auto& other : a_lists.mainRanges)
				if (other.slot != Api::MainRangeSlot::Count && other.order == a_range.order)
					Refuse("{}'s main range {} takes order {}, which {} has", a_who, a_range.name, a_range.order, other.name);
			auto& entry = a_lists.mainRanges[static_cast<std::size_t>(a_range.slot)];
			if (entry.slot != Api::MainRangeSlot::Count)
				Refuse("{} contributes main range slot {}, which another registration has", a_who, fmt::underlying(a_range.slot));
			entry = a_range;
		}

		bool ProgramShaderTaken(const Lists& a_lists, std::uint8_t a_shaderType)
		{
			for (const auto& family : a_lists.drawFamilies)
				if (family.family != Api::DrawFamily::Count && family.program.shaderType == a_shaderType)
					return true;
			for (const auto& family : a_lists.programFamilies)
				if (family.family != Api::ProgramFamily::Count && family.shaderType == a_shaderType)
					return true;
			return false;
		}

		bool ViewRootTaken(const Lists& a_lists, Api::ViewRoot a_root)
		{
			if (a_lists.viewRoots[static_cast<std::size_t>(a_root)].root != Api::ViewRoot::Count)
				return true;
			for (const auto& family : a_lists.drawFamilies)
				if (family.family != Api::DrawFamily::Count && family.faces.root == a_root)
					return true;
			return false;
		}

		// Whether the fields are all set or all unset.
		bool DrawFamilyFacesComplete(const Api::DrawFamilyContribution::Faces& a_faces)
		{
			const int callbacks = (a_faces.declare ? 1 : 0) + (a_faces.record ? 1 : 0) + (a_faces.row ? 1 : 0) + (a_faces.lists ? 1 : 0) + (a_faces.face ? 1 : 0);
			const int data = (a_faces.rowBytes ? 1 : 0) + (a_faces.headerBytes ? 1 : 0) + (a_faces.unitWords ? 1 : 0) + (a_faces.cullGroup ? 1 : 0) +
			                 (a_faces.rowName.empty() ? 0 : 1) + (a_faces.listName.empty() ? 0 : 1) + (a_faces.root < Api::ViewRoot::Count ? 1 : 0);
			return callbacks == 0 ? data == 0 : callbacks == 5 && data == 7;
		}

		// Fatal when anything else has a_register, which a_what of a_who asks for.
		void RequireFreeRegister(const Lists& a_lists, std::string_view a_who, std::string_view a_what, std::uint32_t a_register)
		{
			std::string_view holder;
			if (CoreFrameRegister(a_register))
				holder = "Core";
			for (const auto& binding : a_lists.frameBindings)
				if (binding.textureRegister == a_register)
					holder = binding.name;
			if (const auto texture = a_lists.frameTextureIndices[a_register]; texture != kNoFrameTexture)
				holder = a_lists.frameTextures[texture].name;
			for (const auto& data : a_lists.frameData)
				if (data.textureRegister == a_register)
					holder = data.name;
			if (const auto* contributor = MaterialRegisterAt(a_lists, a_register))
				holder = contributor->name;
			if (!holder.empty())
				Refuse("{}'s {} takes t{}, which {} has", a_who, a_what, a_register, holder);
		}

		// Its registers must ascend, within t16-t127.
		bool MaterialContributorComplete(const Api::MaterialContributor& a_contributor)
		{
			const bool stageValid = (a_contributor.stage == Api::MaterialStage::Replace) == (a_contributor.takesPass != nullptr);
			const auto& materialClass = a_contributor.materialClass;
			const int classCallbacks = (materialClass.owns ? 1 : 0) + (materialClass.bytes ? 1 : 0) + (materialClass.textureFields ? 1 : 0);
			const auto registers = a_contributor.textureRegisters;
			bool registersValid = true;
			for (std::size_t i = 0; i < registers.size(); ++i)
				registersValid = registersValid && registers[i] >= kPixelTextureSlots && registers[i] < kTextureRegisters && (i == 0 || registers[i] > registers[i - 1]);
			return !a_contributor.name.empty() && a_contributor.sample && a_contributor.evaluate && stageValid && (classCallbacks == 0 || classCallbacks == 3) &&
			       registersValid && (!a_contributor.textures || !registers.empty());
		}

		Lists& Registered()
		{
			static Lists lists;
			return lists;
		}

		template <class T>
		const T* OrNull(const T& a_contribution, bool a_given)
		{
			return a_given ? &a_contribution : nullptr;
		}

		class Context final : public Api::InstallContext
		{
		public:
			explicit Context(Lists& a_lists) :
				lists(a_lists) {}

			Api::FrameRowSetId RegisterFrameRowSet(const Api::FrameRowSet& a_pool) override
			{
				// A GPU-written row set has no sample or send.
				if (a_pool.name.empty() || !a_pool.stride || !a_pool.kick || !a_pool.require || (!a_pool.gpuWritten && (!a_pool.sample || !a_pool.send)))
					Refuse("{} registered an incomplete frame row set", feature);
				if (a_pool.stride % Api::kFrameRowAlignment)
					Refuse("{}'s frame row set {} has a stride of {} bytes, not a multiple of {}", feature, a_pool.name, a_pool.stride, Api::kFrameRowAlignment);
				lists.pools.push_back(a_pool);
				const Api::FrameRowSetId id{ static_cast<std::uint32_t>(lists.pools.size() - 1) };
				if (a_pool.textureRegister != ~0u)
					AddFrameBinding({ .name = a_pool.name, .textureRegister = a_pool.textureRegister, .rowSet = id });
				return id;
			}

			void RegisterPass(const Api::PassDef& a_pass) override { Draws::RegisterPassDef(a_pass, feature); }

			void RegisterPayloadProduct(const Api::PayloadProduct& a_product) override
			{
				if (a_product.name.empty() || !a_product.build || !a_product.install)
					Refuse("{} registered an incomplete payload product", feature);
				lists.products.push_back(a_product);
			}

			Api::SceneResourcesId RegisterSceneResources(const Api::SceneResources& a_resources) override
			{
				if (a_resources.name.empty() || !a_resources.setup || !a_resources.postInputs != !a_resources.inputWords)
					Refuse("{} registered incomplete scene resources", feature);
				if (a_resources.inputWords > kSceneResourceInputWords - lists.sceneResourceInputs)
					Refuse("{}'s scene resources {} post words past kSceneResourceInputWords: grow it first", feature, a_resources.name);
				lists.sceneResources.push_back({ a_resources, lists.sceneResourceInputs });
				lists.sceneResourceInputs += a_resources.inputWords;
				return { static_cast<std::uint32_t>(lists.sceneResources.size() - 1) };
			}

			void RegisterCommitHook(const Api::CommitHook& a_hook) override
			{
				if (a_hook.name.empty() || !a_hook.commit)
					Refuse("{} registered an incomplete commit hook", feature);
				lists.commitHooks.push_back(a_hook);
			}

			void RegisterFrameBinding(const Api::FrameBinding& a_binding) override
			{
				if (!a_binding.select)
					Refuse("{} registered an incomplete frame binding", feature);
				AddFrameBinding(a_binding);
			}

			void AddFrameBinding(const Api::FrameBinding& a_binding)
			{
				if (a_binding.name.empty() || a_binding.textureRegister >= kTextureRegisters)
					Refuse("{} registered an incomplete frame binding", feature);
				RequireFreeRegister(lists, feature, fmt::format("frame binding {}", a_binding.name), a_binding.textureRegister);
				if (lists.frameBindings.size() >= kFrameBindingSlots)
					Refuse("{}'s frame binding {} is one past kFrameBindingSlots: grow it first", feature, a_binding.name);
				lists.frameNullKinds[a_binding.textureRegister] = org::runtime::NullViewKind::StructuredBuffer;
				lists.frameBindings.push_back(a_binding);
			}

			void RegisterClassifyInput(const Api::ClassifyInputContribution& a_input) override
			{
				if (a_input.input >= Api::ClassifyInput::Count || !a_input.sample)
					Refuse("{} registered an incomplete classify input", feature);
				auto& sample = lists.classifyInputs[static_cast<std::size_t>(a_input.input)];
				if (sample)
					Refuse("{} registered classify input {}, which another registration has", feature, fmt::underlying(a_input.input));
				sample = a_input.sample;
			}

			void RegisterFrameData(const Api::FrameData& a_data) override
			{
				const auto r = a_data.textureRegister;
				if (a_data.name.empty() || !a_data.contents || !a_data.stride || !a_data.elements || r < kPixelTextureSlots || r >= kTextureRegisters)
					Refuse("{} registered incomplete frame data", feature);
				RequireFreeRegister(lists, feature, fmt::format("frame data {}", a_data.name), r);
				lists.frameNullKinds[r] = org::runtime::NullViewKind::StructuredBuffer;
				lists.frameData.push_back(a_data);
			}

			void RegisterReportLines(const Api::ReportLines& a_lines) override
			{
				// On the scene lane the lines read a component's state, so the component must be registered first.
				const bool component = a_lines.point != Api::ReportPoint::Frame;
				if (component && (!a_lines.component || a_lines.component.index >= lists.coordinatorComponents.size()))
					Refuse("{}'s report lines {} name no registered component", feature, a_lines.name);
				if (a_lines.name.empty() || component != !a_lines.text || component != bool(a_lines.componentText))
					Refuse("{} registered incomplete report lines", feature);
				lists.reportLines.push_back(a_lines);
			}

			bool RegisterOwnedRootsObserver(const Api::OwnedRootsObserver& a_observer) override
			{
				if (!a_observer.updateEntry && !a_observer.afterWrites)
					Refuse("{} registered an incomplete owned roots observer", feature);
				// Nothing would call the observer.
				if (!UpdateEntryInstalled())
					return false;
				lists.ownedRootsObservers.push_back(a_observer);
				return true;
			}

			Api::EngineChannelId RegisterEngineChannel(const Api::EngineChannel& a_channel) override
			{
				if (a_channel.name.empty())
					Refuse("{} registered an engine channel without a name", feature);
				if (std::ranges::find(lists.engineChannels, a_channel.name, &Api::EngineChannel::name) != lists.engineChannels.end())
					Refuse("{}'s engine channel {} has a name another channel has", feature, a_channel.name);
				if (lists.engineChannels.size() >= kEngineChannelSlots)
					Refuse("{}'s engine channel {} is one past kEngineChannelSlots: grow it first", feature, a_channel.name);
				lists.engineChannels.push_back(a_channel);
				return { static_cast<std::uint32_t>(lists.engineChannels.size() - 1) };
			}

			Api::TableFamilyId RegisterTableFamily(const Api::TableFamily& a_family) override
			{
				if (a_family.name.empty() || !a_family.make || !a_family.assign || !a_family.clear)
					Refuse("{} registered an incomplete table family", feature);
				if (lists.tableFamilies.size() >= kTableFamilySlots)
					Refuse("{}'s table family {} is one past kTableFamilySlots: grow it first", feature, a_family.name);
				// The row needs a bit above its shift, and a shifted or biased row needs a record word to ride in.
				if (a_family.recordShift >= 32 || ((a_family.recordShift || a_family.recordBias || !a_family.recordTag) && a_family.recordWord == ~0u))
					Refuse("{}'s table family {} packs its record reference past the word, or into none", feature, a_family.name);
				lists.tableFamilies.push_back(a_family);
				return { static_cast<std::uint32_t>(lists.tableFamilies.size() - 1) };
			}

			Api::CoordinatorComponentId RegisterCoordinatorComponent(const Api::CoordinatorComponent& a_component) override
			{
				const auto& followed = a_component.entryClass;
				if (a_component.name.empty() || !a_component.make || followed.follows >= Api::EntryClass::Count)
					Refuse("{} registered an incomplete coordinator component", feature);
				if (followed.follows != Api::EntryClass::None)
					for (const auto& component : lists.coordinatorComponents)
						if (component.entryClass.follows == followed.follows)
							Refuse("{}'s component {} follows entry class {}, which {} follows", feature, a_component.name, fmt::underlying(followed.follows), component.name);
				lists.coordinatorComponents.push_back(a_component);
				return { static_cast<std::uint32_t>(lists.coordinatorComponents.size() - 1) };
			}

			void RegisterTechnique(const Api::TechniqueContribution& a_technique) override
			{
				if (a_technique.technique >= kTechniqueSlots)
					Refuse("{} registered an incomplete technique contribution", feature);
				auto& entry = lists.techniques[a_technique.technique];
				if (entry.taken)
					Refuse("{} contributes technique {}, which another feature has", feature, a_technique.technique);
				entry = { true, a_technique.objectFlags, a_technique.extras };
			}

			void RegisterGeometryType(const Api::GeometryTypeContribution& a_type) override
			{
				// An entry class needs its parent kinds.
				const auto& entry = a_type.entry;
				const bool entryValid = entry.entryClass < Api::EntryClass::Count &&
				                        (entry.entryClass == Api::EntryClass::None ? !entry.parentKind && !entry.perFrame && !entry.holdsParent : entry.parentKind != 0);
				if (a_type.geometryType >= kGeometryTypeSlots || a_type.itemClass >= Api::FrameValueItemClass::Count || !entryValid ||
					(a_type.categoryRoot && (a_type.categoryRoot.index >= lists.categoryRoots.size() || !lists.categoryRoots[a_type.categoryRoot.index].root)))
					Refuse("{} registered an incomplete geometry type contribution", feature);
				auto& contribution = lists.geometryTypeContributions[a_type.geometryType];
				if (contribution.geometryType != 0xFF)
					Refuse("{} contributes geometry type {}, which another feature has", feature, a_type.geometryType);
				contribution = a_type;
				// One rule per entry class. A second type naming it must name it the same way.
				if (entry.entryClass != Api::EntryClass::None) {
					if (entry.entryClass == Api::EntryClass::ActorOwned)
						Refuse("{}'s geometry type {} names entry class {}, which an entry's owner decides", feature, a_type.geometryType, fmt::underlying(entry.entryClass));
					auto& rule = lists.entryClassRules[static_cast<std::size_t>(entry.entryClass)];
					if (rule.entryClass != Api::EntryClass::None && (rule.perFrame != entry.perFrame || rule.holdsParent != entry.holdsParent))
						Refuse("{}'s geometry type {} names entry class {} unlike another contribution", feature, a_type.geometryType, fmt::underlying(entry.entryClass));
					rule = entry;
				}
			}

			Api::CategoryRootId RegisterCategoryRoots(const Api::CategoryRootsContribution& a_roots) override
			{
				if (!a_roots.root == !a_roots.gather)
					Refuse("{} registered an incomplete category roots contribution", feature);
				lists.categoryRoots.push_back(a_roots);
				return { static_cast<std::uint32_t>(lists.categoryRoots.size() - 1) };
			}

			void RegisterUnheldRoots(const Api::UnheldRootsContribution& a_roots) override
			{
				if (!a_roots.owner || !a_roots.enter || !a_roots.leave || !a_roots.gather)
					Refuse("{} registered an incomplete unheld roots contribution", feature);
				if (lists.unheldRoots.gather)
					Refuse("{} contributes unheld roots, which another feature has", feature);
				lists.unheldRoots = a_roots;
			}

			void RegisterGeometryClaim(const Api::GeometryClaimContribution& a_claim) override
			{
				if (a_claim.family.empty() || !a_claim.claims)
					Refuse("{} registered an incomplete geometry claim", feature);
				lists.geometryClaims.push_back(a_claim);
			}

			Api::FrameGlobalsSlot RegisterFrameGlobals(const Api::FrameGlobalsContribution& a_globals) override
			{
				if (a_globals.name.empty() || !a_globals.floats || !a_globals.capture)
					Refuse("{} registered an incomplete frame-globals contribution", feature);
				if (a_globals.floats > kFrameGlobalsFloats - lists.frameGlobalsFloats)
					Refuse("{}'s frame globals {} are past kFrameGlobalsFloats: grow it first", feature, a_globals.name);
				const std::uint32_t first = lists.frameGlobalsFloats;
				lists.frameGlobals.push_back({ a_globals, first });
				lists.frameGlobalsFloats += a_globals.floats;
				return { first };
			}

			Api::ViewSetId RegisterView(const Api::ViewContribution& a_contribution) override
			{
				const auto& view = a_contribution;
				// An owning set's phase and view bit are checked against Core's and other views' once all are registered.
				const bool owns = view.phase != 0;
				if (!view.shape.viewBits || view.shape.name.empty() || view.shape.prefix.empty() || !view.shape.faces || view.shape.faces > Api::kMaxViewFaces ||
					(owns && !view.covered) || (view.membership == Api::ViewMembership::CategoryRoot && !view.captureRoot))
					Refuse("{} registered an incomplete view contribution", feature);
				// A set without a phase takes nothing from the engine: it only queries existing view bits, and draws unordered buckets, so
				// the ordered families' bits (decals, forward, refraction, water), which need ordinal slots or sorted ranges, are refused.
				constexpr std::uint32_t ordered = Draws::kViewDecal | Draws::kViewForward | Draws::kViewRefraction | Draws::kViewWater;
				if (!owns && ((view.shape.viewBits & ordered) || view.membership == Api::ViewMembership::CategoryRoot || view.cpuPipeline || view.shape.OverMainView()))
					Refuse("{} registers view set {} without a phase, but with ordered view bits or engine ownership", feature, view.shape.name);
				for (const auto& other : lists.views)
					if (other.shape.name == view.shape.name || other.shape.prefix == view.shape.prefix)
						Refuse("{} registers view set {}, whose name or prefix another set has", feature, view.shape.name);
				if (lists.views.size() >= Api::kMaxViewSets)
					Refuse("{} registers view set {}, past Api::kMaxViewSets: grow it first", feature, view.shape.name);
				lists.views.push_back(view);
				return Api::ViewSetAt(lists.views.size() - 1);
			}

			void RegisterViewWork(const Api::ViewWork& a_work) override
			{
				if (!a_work.view || a_work.point >= Api::ViewPoint::Count || !a_work.run)
					Refuse("{} registered incomplete view work", feature);
				lists.viewWork.push_back(a_work);
			}

			void RegisterViewRoot(const Api::ViewRootContribution& a_root) override
			{
				if (a_root.root >= Api::ViewRoot::Count || !a_root.owned)
					Refuse("{} registered an incomplete view root contribution", feature);
				// One owner per root, because a view's owned roots are its owners' answers.
				if (ViewRootTaken(lists, a_root.root))
					Refuse("{} contributes view root {}, which another registration has", feature, fmt::underlying(a_root.root));
				lists.viewRoots[static_cast<std::size_t>(a_root.root)] = a_root;
			}

			void RegisterCullHiddenSource(const Api::CullHiddenSource& a_source) override
			{
				if (!a_source.nodes || a_source.bit > Api::CullHiddenBit::Hidden)
					Refuse("{} registered an incomplete cull hidden source", feature);
				lists.cullHiddenSources.push_back(a_source);
			}

			void RegisterOcclusionMap(const Api::OcclusionMapContribution& a_map) override
			{
				if (a_map.map >= Api::OcclusionMap::Count || !a_map.technique || !a_map.camera)
					Refuse("{} registered an incomplete occlusion map contribution", feature);
				auto& entry = lists.occlusionMaps[static_cast<std::size_t>(a_map.map)];
				if (entry.map != Api::OcclusionMap::Count)
					Refuse("{} contributes occlusion map {}, which another feature has", feature, fmt::underlying(a_map.map));
				entry = a_map;
			}

			void RegisterDrawFamily(const Api::DrawFamilyContribution& a_family) override
			{
				const auto& main = a_family.main;
				const auto& program = a_family.program;
				// One or two colour programs, a write mode of 0-12, and a forward program only with faces.
				const bool programValid = program.shaderType != RE::BSShader::Type::Lighting && program.shaderType < RE::BSShader::Type::Total && !program.name.empty() &&
				                          !program.label.empty() && !program.keyName.empty() && !program.sourcePath.empty() &&
				                          (program.colours == 1 || (program.colours == 2 && program.descriptors.colour2)) && program.writeMode < 13 &&
				                          (a_family.faces.face || !program.descriptors.forward);
				if (a_family.family >= Api::DrawFamily::Count || a_family.resources.index >= lists.sceneResources.size() ||
					!a_family.frame.decide || !a_family.frame.programSource || !main.declare || !main.revision || !main.record || !programValid ||
					!DrawFamilyFacesComplete(a_family.faces) || (program.build == Api::DrawFamilyBuild::VisibilityThenResolve) != (main.target != nullptr))
					Refuse("{} registered an incomplete draw family contribution", feature);
				auto& entry = lists.drawFamilies[static_cast<std::size_t>(a_family.family)];
				if (entry.family != Api::DrawFamily::Count)
					Refuse("{} contributes draw family {}, which another registration has", feature, fmt::underlying(a_family.family));
				// Programs are found by shader type, and the faces' root has one owner.
				if (ProgramShaderTaken(lists, program.shaderType))
					Refuse("{}'s draw family {} takes shader type {}, which another family has", feature, program.name, program.shaderType);
				if (a_family.faces.root < Api::ViewRoot::Count && ViewRootTaken(lists, a_family.faces.root))
					Refuse("{}'s draw family {} draws view root {}, which another registration has", feature, program.name, fmt::underlying(a_family.faces.root));
				entry = a_family;
			}

			void RegisterMainRange(const Api::MainRangeContribution& a_range) override { AddMainRange(lists, feature, a_range); }

			void RegisterHeldGroup(const Api::HeldGroupContribution& a_group) override
			{
				if (a_group.slot < Api::MainRangeSlot::Appended0 || a_group.slot >= Api::MainRangeSlot::Count || a_group.name.empty() || !a_group.propertyFlags ||
					a_group.heldWhile >= Api::ClassifyInput::Count)
					Refuse("{} registered an incomplete held group", feature);
				AddMainRange(lists, feature, { .slot = a_group.slot, .name = a_group.name, .order = a_group.order });
				const auto group = static_cast<std::uint32_t>(a_group.slot) - static_cast<std::uint32_t>(Api::MainRangeSlot::Appended0) + 1;
				lists.heldGroups.push_back({ a_group.heldWhile, group, a_group.propertyFlags });
			}

			void RegisterDeferredRange(const Api::DeferredRangeContribution& a_range) override
			{
				if (a_range.slot >= Api::DeferredRangeSlot::Count || a_range.name.empty() || a_range.timing.empty() || a_range.family >= Api::ProgramFamily::Count || !a_range.draws ||
					!a_range.target || !a_range.state)
					Refuse("{} registered an incomplete deferred range", feature);
				auto& entry = lists.deferredRanges[static_cast<std::size_t>(a_range.slot)];
				if (entry.slot != Api::DeferredRangeSlot::Count)
					Refuse("{} contributes deferred range slot {}, which {} has", feature, fmt::underlying(a_range.slot), entry.name);
				entry = a_range;
			}

			void RegisterPaletteRows(const Api::PaletteRowsContribution& a_rows) override
			{
				const auto& rule = a_rows.rule;
				const bool ruleValid = rule.rowsPerUnit && rule.minUnits && rule.minUnits <= rule.maxUnits &&
				                       (!rule.pow2 || (std::has_single_bit(rule.maxUnits) && std::has_single_bit(rule.octaveSteps)));
				if (a_rows.itemClass == Api::FrameValueItemClass::None || a_rows.itemClass >= Api::FrameValueItemClass::Count || a_rows.name.empty() || !ruleValid ||
					!a_rows.geometrySource || !a_rows.beginRun || !a_rows.sampleChunk || !a_rows.endRun)
					Refuse("{} registered an incomplete palette rows class", feature);
				auto& entry = lists.paletteRows[static_cast<std::size_t>(a_rows.itemClass) - 1];
				if (entry.itemClass != Api::FrameValueItemClass::Count)
					Refuse("{} contributes palette rows class {}, which {} has", feature, fmt::underlying(a_rows.itemClass), entry.name);
				entry = a_rows;
			}

			void RegisterMaterialPort(const Api::MaterialPortContribution& a_port) override
			{
				const auto spaceValid = [](const Api::MaterialStageSpace& a_stage) {
					return a_stage.variables <= kMaxStageVariables && (a_stage.names.empty() || a_stage.names.size() == a_stage.variables) &&
					       a_stage.places.size() == a_stage.names.size() &&
					       std::ranges::all_of(a_stage.sized, [&](const auto& a_sized) { return a_sized.first < a_stage.variables; });
				};
				if (!a_port.kind || a_port.kind >= kMaterialKinds || a_port.shaderType == RE::BSShader::Type::Lighting || a_port.shaderType >= RE::BSShader::Type::Total || a_port.name.empty() || !a_port.propertyRtti ||
					!a_port.materialVtable || !a_port.capture || !a_port.derive || !a_port.evaluate || !a_port.shading || !spaceValid(a_port.vs) || !spaceValid(a_port.ps))
					Refuse("{} registered an incomplete material port", feature);
				// Each frame variable must name a variable of its stage and read only bytes its material has.
				const auto readable = [&](const std::array<Api::MaterialFrameComponent, 4>& a_components) {
					return std::all_of(a_components.begin(), a_components.end(), [&](const Api::MaterialFrameComponent& a_component) {
						return a_component.source + 4u <= a_port.materialBytes &&
						       (a_component.scale == Api::MaterialFrameComponent::kNoScale || a_component.scale + 4u <= a_port.materialBytes);
					});
				};
				if (a_port.frameVariables.size() > Api::kMaxMaterialFrameVariables)
					Refuse("{}'s material port declares more than kMaxMaterialFrameVariables frame variables: grow it first", feature);
				for (const auto& variable : a_port.frameVariables)
					if (variable.variable >= (variable.pixel ? a_port.ps.variables : a_port.vs.variables) || variable.first >= variable.end ||
						variable.end > a_port.materialBytes || !readable(variable.components) || !readable(variable.alternate))
						Refuse("{}'s material port declares a frame variable outside its space or material", feature);
				for (const auto& port : lists.materialPorts)
					if (!port.name.empty() && (port.kind == a_port.kind || port.shaderType == a_port.shaderType))
						Refuse("{}'s material port takes kind {} and shader type {}, one of which {} has", feature, a_port.kind, a_port.shaderType, port.name);
				lists.materialPorts[a_port.kind] = a_port;
			}

			void RegisterProgramFamily(const Api::ProgramFamilyContribution& a_family) override
			{
				if (a_family.family >= Api::ProgramFamily::Count || a_family.shaderType == RE::BSShader::Type::Lighting || a_family.shaderType >= RE::BSShader::Type::Total ||
					a_family.name.empty() || a_family.keyName.empty() || a_family.sourcePath.empty() || !a_family.programSource)
					Refuse("{} registered an incomplete program family", feature);
				auto& entry = lists.programFamilies[static_cast<std::size_t>(a_family.family)];
				if (entry.family != Api::ProgramFamily::Count)
					Refuse("{} contributes program family {}, which {} has", feature, a_family.name, entry.name);
				if (ProgramShaderTaken(lists, a_family.shaderType))
					Refuse("{}'s program family {} takes shader type {}, which another family has", feature, a_family.name, a_family.shaderType);
				entry = a_family;
			}

			void RegisterFrameConstantRow(const Api::FrameConstantRow& a_row) override
			{
				if (a_row.name.empty() || !a_row.sample == !a_row.capture || a_row.row < kFrameConstantRowFirst || a_row.row >= kFrameConstantRowsEnd)
					Refuse("{} registered an incomplete frame constant row", feature);
				for (const auto& row : lists.frameConstantRows)
					if (row.row == a_row.row)
						Refuse("{}'s frame constant row {} takes c{}, which {} has", feature, a_row.name, a_row.row, row.name);
				lists.frameConstantRows.push_back({ a_row, a_row.capture ? RegisterFrameGlobals({ a_row.name, 4, a_row.capture }).first : 0u });
			}

			void RegisterFrameTexture(const Api::FrameTexture& a_texture) override
			{
				const auto r = a_texture.textureRegister;
				const bool graphIds = std::ranges::any_of(a_texture.graphResources, [](std::string_view a_id) { return !a_id.empty(); });
				if (a_texture.name.empty() || (a_texture.graphId && !graphIds) || (a_texture.standingGraphId && !a_texture.graphId) ||
					r < kPixelTextureSlots || r >= kTextureRegisters)
					Refuse("{} registered an incomplete frame texture", feature);
				RequireFreeRegister(lists, feature, fmt::format("frame texture {}", a_texture.name), r);
				if (lists.frameTextures.size() >= kFrameTextureSlots)
					Refuse("{}'s frame texture {} is one past kFrameTextureSlots: grow it first", feature, a_texture.name);
				lists.frameTextureIndices[r] = static_cast<std::uint8_t>(lists.frameTextures.size());
				lists.frameNullKinds[r] = a_texture.declared;
				lists.frameTextures.push_back(a_texture);
			}

			void RegisterShadingField(const Api::ShadingFieldContribution& a_field) override
			{
				if (a_field.field >= Api::ShadingRowField::Count || a_field.name.empty() || !a_field.capture ||
					(a_field.members != Api::EntryClass::None && !a_field.membership) || a_field.members >= Api::EntryClass::Count ||
					(a_field.rowsOf && (a_field.rowsOf.index >= lists.pools.size() || !lists.pools[a_field.rowsOf.index].postRows)))
					Refuse("{} registered an incomplete shading field", feature);
				if (std::exchange(lists.shadingFieldTaken[static_cast<std::size_t>(a_field.field)], true))
					Refuse("{} contributes shading field {} ({}), which another registration has", feature, a_field.name, fmt::underlying(a_field.field));
				lists.shadingFields.push_back(a_field);
			}

			void RegisterCullBinding(const Api::CullBinding& a_binding) override
			{
				if (a_binding.slot >= Api::CullBindingSlot::Count || a_binding.name.empty() || !a_binding.select)
					Refuse("{} registered an incomplete cull binding", feature);
				auto& taken = lists.cullBindings[static_cast<std::size_t>(a_binding.slot)];
				if (taken.select)
					Refuse("{}'s cull binding {} takes slot {}, which {} has", feature, a_binding.name, fmt::underlying(a_binding.slot), taken.name);
				taken = a_binding;
			}

			// Each contributor's registers take consecutive feature texture slots.
			void RegisterMaterialContributor(const Api::MaterialContributor& a_contributor) override
			{
				if (!MaterialContributorComplete(a_contributor))
					Refuse("{} registered an incomplete material contributor", feature);
				const auto registers = a_contributor.textureRegisters;
				for (const std::uint32_t r : registers)
					RequireFreeRegister(lists, feature, fmt::format("material contributor {}", a_contributor.name), r);
				if (!registers.empty())
					for (const auto& other : lists.materialContributors)
						if (!other.textureRegisters.empty() && registers.front() <= other.textureRegisters.back() && other.textureRegisters.front() <= registers.back())
							Refuse("{}'s material contributor {} takes t{}-t{}, which overlap {}'s", feature, a_contributor.name, registers.front(), registers.back(), other.name);
				// The feature texture slots are frozen by the row header and the HLSL decode.
				constexpr std::uint32_t first = PulledSource::kFirstFeatureTexture, end = first + kFeatureTextureSlots;
				if (!registers.empty() && (registers.front() < first || registers.back() >= end))
					Refuse("{}'s material contributor {} takes t{}-t{}, outside the features' t{}-t{}", feature, a_contributor.name,
						registers.front(), registers.back(), first, end - 1);
				if (lists.materialTextureRegisters + registers.size() > kFeatureTextureSlots)
					Refuse("{}'s material contributor {} takes registers past kFeatureTextureSlots", feature, a_contributor.name);
				if (a_contributor.witnessWords > kMaterialContributorWitnessWords - lists.materialWitnessWords)
					Refuse("{}'s material contributor {} writes witness words past kMaterialContributorWitnessWords: grow it first", feature, a_contributor.name);
				if (lists.materialContributors.size() >= kMaterialContributorSlots)
					Refuse("{}'s material contributor {} is one past kMaterialContributorSlots: grow it first", feature, a_contributor.name);
				lists.materialTextureRegisters += static_cast<std::uint32_t>(registers.size());
				lists.materialWitnessWords += a_contributor.witnessWords;
				lists.materialContributors.push_back({ a_contributor });
			}

			Api::ReferenceFactId RegisterReferenceFact(const Api::ReferenceFact& a_fact) override
			{
				auto& rules = lists.lightingJoinRules;
				const bool valued = a_fact.value != nullptr;
				if (a_fact.name.empty() || valued == (a_fact.sample != nullptr) || (valued ? a_fact.width == 0 || a_fact.width > 16 : a_fact.width != 1))
					Refuse("{} registered an incomplete reference fact", feature);
				if (rules.factCount >= kReferenceFactSlots)
					Refuse("{}'s reference fact {} is one past kReferenceFactSlots: grow it first", feature, a_fact.name);
				if (rules.factBits + a_fact.width > 32)
					Refuse("{}'s reference fact {} does not fit the node record's 32 fact bits", feature, a_fact.name);
				const std::uint32_t first = rules.factBits;
				const std::uint32_t mask = (1u << a_fact.width) - 1u;
				if (valued && (a_fact.noneValue & ~mask))
					Refuse("{}'s reference fact {} has a none value past its width", feature, a_fact.name);
				rules.facts[rules.factCount++] = { a_fact, first };
				rules.factBits += a_fact.width;
				rules.factsNone |= (valued ? a_fact.noneValue : (a_fact.none ? 1u : 0u)) << first;
				return { first, a_fact.width };
			}

			Api::GeometryExtraId DeclareGeometryExtra(std::string_view a_extraName) override
			{
				auto& rules = lists.lightingJoinRules;
				if (a_extraName.empty())
					Refuse("{} declared a geometry extra without a name", feature);
				for (std::uint32_t e = 0; e < rules.geometryExtraCount; ++e)
					if (rules.geometryExtras[e] == a_extraName)
						Refuse("{} declared geometry extra {}, which is declared", feature, a_extraName);
				if (rules.geometryExtraCount >= rules.geometryExtras.size())
					Refuse("{}'s geometry extra {} is one past kGeometryExtraSlots: grow it first", feature, a_extraName);
				rules.geometryExtras[rules.geometryExtraCount] = std::string(a_extraName);
				return { rules.geometryExtraCount++ };
			}

			void RegisterPropertyBits(const Api::PropertyBits& a_bits) override
			{
				auto& rules = lists.lightingJoinRules;
				if (a_bits.name.empty() || !a_bits.bits || !a_bits.capture)
					Refuse("{} registered incomplete property bits", feature);
				if (a_bits.bits & rules.propertyBitsTaken)
					Refuse("{}'s property bits {} ({:#x}) take bits another registration has", feature, a_bits.name, a_bits.bits);
				if (rules.propertyBitsCount >= kPropertyBitsSlots)
					Refuse("{}'s property bits {} are one past kPropertyBitsSlots: grow it first", feature, a_bits.name);
				rules.propertyBits[rules.propertyBitsCount++] = a_bits;
				rules.propertyBitsTaken = static_cast<std::uint16_t>(rules.propertyBitsTaken | a_bits.bits);
			}

			void RegisterFeatureObjectBit(const Api::FeatureObjectBit& a_bit) override
			{
				auto& rules = lists.lightingJoinRules;
				// An exclusion is below 1 << 8: the CPU pipeline's Sun lanes carry them in 8 lane flag bits (Direct::kLaneSunCasterExclusionMask).
				if (!std::has_single_bit(a_bit.bit) || (a_bit.excludesSunCasters && a_bit.bit >= (1u << 8)) || !a_bit.applies || (a_bit.recordFlag && !std::has_single_bit(a_bit.recordFlag)))
					Refuse("{} registered an incomplete feature object bit", feature);
				if (rules.featureBitsTaken & a_bit.bit)
					Refuse("{}'s feature object bit {:#x} is another registration's", feature, a_bit.bit);
				if (rules.featureBitCount >= kFeatureObjectBitSlots)
					Refuse("{}'s feature object bit {:#x} is one past kFeatureObjectBitSlots: grow it first", feature, a_bit.bit);
				for (std::uint32_t i = 0; i < rules.featureBitCount; ++i)
					if (a_bit.recordFlag && rules.featureBits[i].recordFlag == a_bit.recordFlag)
						Refuse("{}'s feature object bit {:#x} has the record flag {:#x} of another", feature, a_bit.bit, a_bit.recordFlag);
				rules.featureBits[rules.featureBitCount++] = a_bit;
				rules.featureBitsTaken |= a_bit.bit;
				if (a_bit.excludesSunCasters)
					rules.sunCasterExclusions |= a_bit.bit;
				if (a_bit.emissiveScale) {
					if (rules.emissiveScale)
						Refuse("{} registered a second emissive scale", feature);
					rules.emissiveScale = a_bit.emissiveScale;
					rules.emissiveScaleBit = a_bit.bit;
				}
			}

			void DeclarePerDrawBuffer(const Api::PerDrawBuffer& a_buffer) override
			{
				const auto stage = static_cast<std::size_t>(a_buffer.stage);
				if (a_buffer.name.empty() || stage >= lists.perDrawMasks.size() || a_buffer.constantRegister >= kConstantBufferRegisters)
					Refuse("{} declared an incomplete per-draw buffer", feature);
				const std::uint32_t bit = 1u << a_buffer.constantRegister;
				if (CorePerDrawMask(a_buffer.stage) & bit)
					Refuse("{}'s per-draw buffer {} takes b{}, which Core binds per draw", feature, a_buffer.name, a_buffer.constantRegister);
				if (lists.perDrawMasks[stage] & bit)
					Refuse("{}'s per-draw buffer {} takes b{}, which another declaration has", feature, a_buffer.name, a_buffer.constantRegister);
				lists.perDrawMasks[stage] |= bit;
			}

			std::string_view feature;

		private:
			Lists& lists;
		};
	}

	void PreflightFeatures(std::span<const Api::Feature> a_features)
	{
		for (const auto& feature : a_features)
			if (feature.preflight)
				feature.preflight();
	}

	void InstallEarlyHooks(std::span<const Api::Feature> a_features)
	{
		static bool installed = false;
		if (std::exchange(installed, true) || Registered().installed)
			Refuse("the features' early hooks were installed twice, or after the features");
		for (const auto& feature : a_features)
			if (feature.earlyHooks)
				feature.earlyHooks();
	}

	void InstallFeatures(std::span<const Api::Feature> a_features, std::span<const Api::Feature> a_integrations, std::span<const Api::EpochDef> a_schedule)
	{
		auto& lists = Registered();
		if (std::exchange(lists.installed, true))
			Refuse("the features were installed twice");
		// Core's passes register first, so a feature reusing a Core key fails its install.
		Draws::RegisterCorePasses();
		lists.materialPorts[kMaterialKindLighting] = CoreLightingPort();
		Context context(lists);
		for (const auto& feature : a_features) {
			context.feature = feature.name;
			if (feature.install)
				feature.install(context);
		}
		// After every feature, because integrations may name what a feature registered. Nothing calls hooks of theirs.
		for (const auto& integration : a_integrations) {
			if (integration.earlyHooks || integration.preflight)
				Refuse("integration {} has early hooks or a preflight", integration.name);
			context.feature = integration.name;
			if (integration.install)
				integration.install(context);
		}
		ResolveViews(lists.views, lists.viewWork, lists.viewRoots, lists.cullHiddenSources);
		ResolveShadowViews(lists.occlusionMaps);
		ResolveViewBits();
		ResolveDrawFamilies(lists.drawFamilies);
		ResolveMainRanges(lists.mainRanges);
		ResolveMaterialPorts(lists.materialPorts);
		ResolveMaterialContributors(lists.materialContributors);
		ResolveProgramFamilies(lists.programFamilies);
		ResolveDeferredRanges(lists.deferredRanges);
		std::ranges::sort(lists.frameConstantRows, {}, &FrameConstantRowEntry::row);
		// A schedule key that nobody registered fails the install.
		Draws::ResolveSchedule(a_schedule);
	}

	std::span<const Api::FrameRowSet> RegisteredRowSets() { return Registered().pools; }
	std::span<const Api::PayloadProduct> RegisteredProducts() { return Registered().products; }
	std::span<const SceneResourcesEntry> RegisteredSceneResources() { return Registered().sceneResources; }
	std::span<const Api::CommitHook> RegisteredCommitHooks() { return Registered().commitHooks; }
	std::span<const Api::FrameBinding> RegisteredFrameBindings() { return Registered().frameBindings; }
	std::span<const FrameConstantRowEntry> RegisteredFrameConstantRows() { return Registered().frameConstantRows; }
	std::span<const Api::FrameTexture> RegisteredFrameTextures() { return Registered().frameTextures; }
	std::span<const Api::FrameData> RegisteredFrameData() { return Registered().frameData; }
	std::span<const std::uint8_t> FrameTextureIndices() { return Registered().frameTextureIndices; }
	org::runtime::NullViewKind FrameNullKind(std::uint32_t a_register) { return Registered().frameNullKinds[a_register]; }
	std::span<const Api::ReportLines> RegisteredReportLines() { return Registered().reportLines; }
	std::span<const Api::OwnedRootsObserver> RegisteredOwnedRootsObservers() { return Registered().ownedRootsObservers; }
	std::span<const Api::EngineChannel> RegisteredEngineChannels() { return Registered().engineChannels; }
	std::span<const Api::TableFamily> RegisteredTableFamilies() { return Registered().tableFamilies; }
	std::span<const Api::CoordinatorComponent> RegisteredCoordinatorComponents() { return Registered().coordinatorComponents; }
	const TechniqueEntries& RegisteredTechniques() { return Registered().techniques; }
	const GeometryTypeContributions& RegisteredGeometryTypeContributions() { return Registered().geometryTypeContributions; }
	const EntryClassRules& RegisteredEntryClassRules() { return Registered().entryClassRules; }
	std::span<const Api::CategoryRootsContribution> RegisteredCategoryRoots() { return Registered().categoryRoots; }
	const Api::UnheldRootsContribution& RegisteredUnheldRoots() { return Registered().unheldRoots; }
	std::string_view ClaimedBy(const Api::GeometryClaimFacts& a_facts)
	{
		for (const auto& claim : Registered().geometryClaims)
			if (claim.claims(a_facts))
				return claim.family;
		return {};
	}
	std::span<const FrameGlobalsEntry> RegisteredFrameGlobals() { return Registered().frameGlobals; }
	const ClassifyInputSamplers& RegisteredClassifyInputs() { return Registered().classifyInputs; }
	std::span<const HeldGroupEntry> HeldGroups() { return Registered().heldGroups; }
	std::span<const Api::ShadingFieldContribution> ShadingFields() { return Registered().shadingFields; }
	const Api::CullBinding* CullBindingOf(Api::CullBindingSlot a_slot)
	{
		const auto& binding = Registered().cullBindings[static_cast<std::size_t>(a_slot)];
		return OrNull(binding, binding.select);
	}
	const Api::PaletteRowsContribution* PaletteRows(Api::FrameValueItemClass a_class)
	{
		const auto index = static_cast<std::size_t>(a_class);
		if (index == 0 || index > Api::kPaletteRowsClasses)
			return nullptr;
		const auto& rows = Registered().paletteRows[index - 1];
		return OrNull(rows, rows.itemClass != Api::FrameValueItemClass::Count);
	}
	const LightingJoinRules& RegisteredLightingJoinRules() { return Registered().lightingJoinRules; }
}
