#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWindScene.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWindTables.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Extensions/SceneResources.h"
#include "SceneRenderer/Render/Payload/Uploads.h"
#include "SceneRenderer/Render/Payload/Versioned.h"
#include "SceneRenderer/Render/Resources/SceneBufferSet.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/PresentationClock.h"
#include "Snapshot/Publication.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Gpu/SetupPrograms.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>

namespace DCLF::Features::TreeWind
{
	namespace
	{
		Api::SceneResourcesId sceneId;  // install

		// What SetupGeometry's TreeAnim case reads.
		REL::Relocation<std::uintptr_t> treeWindFadeStart{ REL::Offset(Address::kTreeWindFadeStart) };
		REL::Relocation<std::uintptr_t> treeWindFadeEnd{ REL::Offset(Address::kTreeWindFadeEnd) };
		REL::Relocation<std::uintptr_t> treeWindTimerScale{ REL::Offset(Address::kTreeWindTimerScale) };
		// Its +0x304 holds the global wind magnitude.
		REL::Relocation<std::uintptr_t> treeWindSource{ REL::Offset(Engine::Address::kShadowSceneNode) };
		// BSTreeManager: +0x78 is the gust speed, +0x80 the squared range of its update.
		REL::Relocation<std::uintptr_t> treeManager{ REL::Offset(Address::kTreeManager) };
		REL::Relocation<std::uintptr_t> frameSeconds{ REL::Offset(Address::kFrameSeconds) };

		float GlobalFloat(const REL::Relocation<std::uintptr_t>& a_at)
		{
			return *reinterpret_cast<const float*>(a_at.address());
		}

		// The tree clock inputs, taken on the game side. After them the summed seconds of the game updates: whole seconds, then the rest, since one
		// float would step unevenly after some hours.
		constexpr std::uint32_t kSummedWhole = sizeof(TreeWindFrame) / sizeof(float), kSummedRest = kSummedWhole + 1;
		constexpr std::uint32_t kFrameFloats = kSummedRest + 1;
		static_assert(sizeof(TreeWindFrame) == kSummedWhole * sizeof(float));
		Api::FrameGlobalsSlot frameSlot;  // install

		/** @brief Game side, after Main::Update. */
		TreeWindFrame CaptureTreeWindFrame()
		{
			TreeWindFrame frame;
			frame.deltaTime = GlobalFloat(frameSeconds);
			if (auto* camera = CS_ENGINE_READ(Camera, RE::Main::WorldRootCamera())) {
				frame.camera[0] = camera->world.translate.x;
				frame.camera[1] = camera->world.translate.y;
				frame.camera[2] = camera->world.translate.z;
			}
			if (const auto manager = *reinterpret_cast<const std::uintptr_t*>(treeManager.address())) {
				frame.windSpeed = *reinterpret_cast<const float*>(manager + 0x78);
				frame.maxDistance2 = *reinterpret_cast<const float*>(manager + 0x80);
			}
			// The scene node is made at renderer init. Before that the wind stays 0.
			if (const auto source = *reinterpret_cast<const std::uintptr_t*>(treeWindSource.address()))
				frame.windMagnitude = *reinterpret_cast<const float*>(source + 0x304);
			frame.fadeStart = GlobalFloat(treeWindFadeStart);
			frame.fadeEnd = GlobalFloat(treeWindFadeEnd);
			frame.timerScale = GlobalFloat(treeWindTimerScale);
			return frame;
		}

		void CaptureFrameGlobals(float* a_out)
		{
			const auto frame = CaptureTreeWindFrame();
			std::memcpy(a_out, &frame, sizeof(frame));
			// Once a game update, so an update whose ticket no render draws keeps its time.
			static double seconds = 0.0;
			seconds += frame.deltaTime;
			const double whole = std::floor(seconds);
			a_out[kSummedWhole] = static_cast<float>(whole);
			a_out[kSummedRest] = static_cast<float>(seconds - whole);
		}

		/** @brief The ticket's inputs with the step to the render's game time, so the clocks move every render and never pass the newest ticket. */
		TreeWindFrame SampleTreeWindFrame(TreeWindScene& a_scene)
		{
			TreeWindFrame frame = TicketWindFrame();
			if (!frameSlot)
				return frame;
			const auto& globals = FrameGlobals::Current();
			// Measured from the drawn eye. With the game camera's position, late look's third-person orbit would sway the trees.
			const auto eye = Snapshot::FrameCamera::DrawnEye();
			frame.camera[0] = eye.x;
			frame.camera[1] = eye.y;
			frame.camera[2] = eye.z;
			const double summed = static_cast<double>(globals.features[frameSlot.first + kSummedWhole]) + globals.features[frameSlot.first + kSummedRest];
			const double seconds = Snapshot::PresentationClock::AtGameTime(a_scene.clockSeconds, globals.gameTime, summed);
			const double step = a_scene.haveDrawnSeconds ? seconds - a_scene.drawnSeconds : frame.deltaTime;
			frame.deltaTime = static_cast<float>((std::max)(step, 0.0));
			a_scene.drawnSeconds = (std::max)(seconds, a_scene.drawnSeconds);
			a_scene.haveDrawnSeconds = true;
			return frame;
		}

		const SetupPrograms::Compute kTreeWindProgram{ "DCLF tree wind", [] { return ComputeProgram::Desc{ .source = kShader, .constantWords = kTreeWindConstantWords }; } };

		std::shared_ptr<void> Setup(Api::SceneResourcesSetup& a_setup)
		{
			using org::services::GrowableContents;
			auto scene = std::make_shared<TreeWindScene>();
			scene->treeWind = kTreeWindProgram.Get();
			const std::uint32_t trees = kInitialTrees;
			scene->treeClocks = Draws::MakeVersioned(a_setup.StructuredBuffer(trees, sizeof(TreeClock), "cs.dclf.tree-clocks", true),
				{ .extent = { 0, sizeof(TreeClock), sizeof(TreeClock) } });
			scene->treeFrameBuffer = a_setup.StructuredBuffer(1, sizeof(TreeWindFrameRow), "cs.dclf.tree-frame");
			// Zero-filled, since a zero generation is never a listing's.
			for (std::uint32_t h = 0; h < 2; ++h)
				scene->treeWindRows[h] = Draws::MakeVersioned(a_setup.StructuredBuffer((trees + 1) * kTreeWindEntryRows, 16, h ? "cs.dclf.tree-wind1" : "cs.dclf.tree-wind0", true),
					{ .extent = { kTreeWindEntryRows * 16, kTreeWindEntryRows * 16, 16 }, .contents = GrowableContents::Zero });
			a_setup.PerFamily(TreeFamilyId(), { scene->treeClocks, scene->treeWindRows[0], scene->treeWindRows[1] });
			a_setup.Plain(scene->treeFrameBuffer);
			return scene;
		}

		/**
		 * @brief TreeWindCS's carry for render a_render. While it has not stepped trees in the adopted clocks (a growth's, whose contents are
		 * undefined), it takes each clock from the version it last stepped. The wind version it writes is held until it writes that parity
		 * again (WindReadCarry). A repeat commit of the render gets the same answer.
		 */
		std::uint32_t CarryClocks(const Draws::NamedVersions& a_adopted, TreeWindScene& a_scene, std::uint64_t a_render)
		{
			if (a_scene.clocksCarryRender != a_render) {
				a_scene.clocksCarryRender = a_render;
				Draws::LetGo(a_scene.clocksCarry);
				const auto& clocks = a_adopted.Of(a_scene.treeClocks);
				if (a_scene.clocksStepped.serial != clocks.serial) {
					if (a_scene.clocksStepped.version)
						a_scene.clocksCarry = a_scene.clocksStepped;
					if (a_scene.treeCount)
						a_scene.clocksStepped = clocks;
				}
				// Entry 0 is written every render, whatever the tree count.
				const std::uint32_t slot = static_cast<std::uint32_t>(a_render & 1);
				const auto& wind = a_adopted.Of(a_scene.treeWindRows[slot]);
				if (auto& written = a_scene.windWritten[slot]; written.serial != wind.serial) {
					Draws::LetGo(written);
					written = wind;
				}
			}
			return a_scene.clocksCarry.version ? a_scene.clocksCarry.srvIndex : 0u;
		}

		/** @brief Whether rows made from a_now differ from the ones made before it from a_before. */
		bool WindChanges(const TreeWindFrame& a_now, const TreeWindFrame& a_before)
		{
			// Without a gust speed the amplitude stays, and without a magnitude the clock does not show.
			const bool still = a_now.deltaTime == 0.0f || (a_now.windSpeed == 0.0f && a_now.windMagnitude == 0.0f);
			auto before = a_before;
			before.deltaTime = a_now.deltaTime;
			return !still || std::memcmp(&a_now, &before, sizeof(a_now)) != 0;
		}

		/** @brief Likewise for trees whose clocks stand. */
		bool FadeChanges(const TreeWindFrame& a_now, const TreeWindFrame& a_before)
		{
			auto before = a_before;
			before.deltaTime = a_now.deltaTime;
			before.windSpeed = a_now.windSpeed;
			before.maxDistance2 = a_now.maxDistance2;
			return std::memcmp(&a_now, &before, sizeof(a_now)) != 0;
		}

		/** @brief At the commit whose pass writes the wind rows. This render reads the last one's. */
		void FollowWind(TreeWindScene& a_scene, const TreeTables& a_tables, std::uint64_t a_render)
		{
			auto& read = a_scene.windRead;
			if (read.render == a_render)
				return;
			// After a render that wrote none, the rows are older ones.
			const bool follows = read.render + 1 == a_render;
			read.readInputs = follows ? read.inputs : TreeWindFrame{};
			read.readListings = follows ? read.listings : 0u;
			read.readChanges = follows ? read.changes : ++read.changes;
			read.readFades = follows ? read.fades : ++read.fades;
			if (!follows || FadeChanges(a_scene.treeInputs, read.inputs))
				++read.fades;
			if (!follows || WindChanges(a_scene.treeInputs, read.inputs))
				++read.changes;
			read.render = a_render;
			read.inputs = a_scene.treeInputs;
			read.listings = a_scene.treeCount ? a_tables.generations : 0u;
		}

		// Only the depth commit's graph runs the pass that reads the frame row.
		void Commit(const Api::CommitContext& a_commit)
		{
			auto* scene = SceneOf(a_commit.scene);
			if (!scene)
				return;
			const auto& tables = TreesOf(a_commit.tables);
			scene->treeCount = tables.rows <= a_commit.adopted.Of(scene->treeClocks).units ? tables.rows : 0u;
			if (scene->treeFrame != a_commit.frame) {
				scene->treeFrame = a_commit.frame;
				scene->treeInputs = SampleTreeWindFrame(*scene);
			}
			if (a_commit.kind != Api::CommitKind::Depth)
				return;
			const std::uint64_t render = Scene::FrameView::Get().RenderSerial();
			const std::uint32_t carry = CarryClocks(a_commit.adopted, *scene, render);
			FollowWind(*scene, tables, render);
			const TreeWindFrameRow row{ scene->treeCount, static_cast<std::uint32_t>(render & 1), scene->treeFrame, SeedsIndex(), scene->treeInputs, carry, 0 };
			a_commit.uploads(scene->treeFrameBuffer, &row, sizeof(row), 0);
		}

		// t124 reads what the previous render wrote, or its carry while a growth's version is unwritten.
		void SelectWind(Api::FrameBindingSelect& a_select)
		{
			if (const auto* scene = SceneOf(a_select.scene)) {
				const auto render = Scene::FrameView::Get().RenderSerial();
				if (const auto carry = a_select.renderThread && a_select.adopted ? scene->WindReadCarry(*a_select.adopted, render) : 0u) {
					a_select.index = carry;
					return;
				}
				a_select.buffer = &scene->WindReadBuffer(render);
			}
		}
	}

	TreeWindFrame TicketWindFrame()
	{
		TreeWindFrame frame;
		if (frameSlot)
			std::memcpy(&frame, &FrameGlobals::Current().features[frameSlot.first], sizeof(frame));
		return frame;
	}

	TreeWindScene* SceneOf(const Draws::SceneBuffers& a_scene)
	{
		return Extensions::SceneResourcesOf<TreeWindScene>(a_scene, sceneId);
	}

	std::shared_ptr<TreeWindScene> SharedSceneOf(const Draws::SceneBuffers& a_scene)
	{
		return Extensions::SharedSceneResourcesOf<TreeWindScene>(a_scene, sceneId);
	}

	Wind WindOf(const Api::CommitContext& a_commit)
	{
		const auto* scene = SceneOf(a_commit.scene);
		const auto* family = a_commit.tables.families.Find(TreeFamilyId());
		if (!scene || !family)
			return {};
		const auto render = Scene::FrameView::Get().RenderSerial();
		const auto carry = scene->WindReadCarry(a_commit.adopted, render);
		const auto& read = scene->windRead;
		return { carry ? carry : a_commit.adopted.Of(scene->WindReadBuffer(render)).srvIndex, scene->treeInputs.fadeEnd, &family->objectRow, &family->rowTag,
			read.readChanges, read.readFades, read.readListings, { read.readInputs.camera[0], read.readInputs.camera[1], read.readInputs.camera[2] }, read.readInputs.fadeStart };
	}

	void RegisterScene(Api::InstallContext& a_context)
	{
		frameSlot = a_context.RegisterFrameGlobals({ .name = "tree-wind-frame", .floats = kFrameFloats, .capture = &CaptureFrameGlobals });
		sceneId = a_context.RegisterSceneResources({ .name = "tree-wind", .setup = &Setup });
		a_context.RegisterCommitHook({ .name = "tree-wind", .commit = &Commit });
		a_context.RegisterFrameBinding({ .name = "tree wind SRV", .textureRegister = kWindRegister, .select = &SelectWind });
	}
}
