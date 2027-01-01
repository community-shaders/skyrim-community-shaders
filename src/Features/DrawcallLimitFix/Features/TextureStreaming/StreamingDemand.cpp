// What the scene asks of each streamed texture, read by the streaming worker a few times a second from immutable tables.

#include "Features/DrawcallLimitFix/Features/TextureStreaming/TextureStreaming.h"

#include "EnginePorts/Textures/TextureFeedback.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/Pipelines/ProgramFamilySlots.h"
#include "SceneRenderer/Render/Direct/Direct.h"
#include "SceneRenderer/Scene/Model/Lookups.h"
#include "SceneRenderer/Scene/Model/Publication.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "TextureStreaming/Policy.h"
#include "TextureStreaming/Streamer.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <vector>

namespace DCLF::Features::Streaming
{
	namespace
	{
		// The last answer of the frame values: the objects' bounds and the camera they were drawn with.
		std::unique_ptr<Direct::SnapshotSpheres> spheres;
		Direct::SphereCamera shownCamera;
		// The last camera that showed the world differs while the world map hides it: the objects keep that camera's textures, so the map closes on
		// a sharp world.
		Direct::SphereCamera worldCamera;

		constexpr float kNone = std::numeric_limits<float>::infinity();

		/** @brief What one tick asks of a material. */
		struct Footprints
		{
			float distance = kNone;  // estimates from distance
			float visible = kNone;   // what is on screen
		};
		std::vector<Footprints> footprints;

		/** @brief The shaders' last report of a material or grass draw slot, kept a while: a surface out of view keeps its resolution until the policy lets it go. */
		struct Report
		{
			static constexpr std::uint8_t kTicks = 32;

			const void* key = nullptr;  // the material, or the bucket's diffuse: a slot may pass to another
			float footprint = kNone;
			std::uint8_t age = kTicks;

			bool Kept() const { return age < kTicks; }
			/** @brief A tick. a_now is its report. a_hidden: nothing that reports is drawn, so no report grows old. */
			void Step(const void* a_key, const std::optional<float>& a_now, bool a_hidden)
			{
				if (key != a_key)
					*this = { .key = a_key };
				if (a_now) {
					footprint = *a_now;
					age = 0;
				} else if (!a_hidden && Kept()) {
					++age;
				}
			}
		};
		std::vector<Report> materialReports, grassReports;  // by slot
		// The newest copy's words (EnginePorts/Textures/TextureFeedback.h).
		std::vector<std::uint32_t> feedbackCopy;

		/** @brief Of the objects' shaders, only Lighting reports the resolution it wants (DCLF_TEX_FEEDBACK). */
		bool Reports(const SceneTables& a_tables, const ObjectRecord& a_object)
		{
			return a_object.pipelineIndex < a_tables.pipelines.size() && KeyFamily(a_tables.pipelines[a_object.pipelineIndex].rasterFlags) == Api::ProgramFamily::Count;
		}

		template <class Views>
		void NoteViews(TextureStreaming::DemandSink& a_sink, const Views& a_views, float a_footprint, TextureStreaming::DemandKind a_kind)
		{
			for (const auto* view : a_views)
				if (view)
					a_sink.Note(view, a_footprint, a_kind);
		}

		// Every live grass texture keeps what a plant this many radii away shows, in view or not. A window much coarser than the surface can fail
		// the alpha test everywhere, and grass that draws nothing would never report that it wants more.
		constexpr float kGrassRadii = 4.0f;
		constexpr float kGrassRadiiUnmeasured = 1.0f;  // with feedback off nothing asks for the nearest plants

		/** @brief a_reported gives a word's footprint if it is of the newest copy's epochs. */
		template <class Reported>
		void GrassDemand(TextureStreaming::DemandSink& a_sink, bool a_feedback, float a_pixelsPerRadian, float a_scale, bool a_hidden, const Reported& a_reported)
		{
			const auto views = TextureFeedback::PublishedGrassViews();
			if (!views)
				return;
			const float floor = TextureStreaming::Policy::FootprintAtRadii(a_feedback ? kGrassRadii : kGrassRadiiUnmeasured, a_pixelsPerRadian, a_scale);
			const std::size_t count = std::min<std::size_t>(views->size(), TextureFeedback::kGrassSlots);
			grassReports.resize(count);
			for (std::size_t slot = 0; slot < count; ++slot) {
				const auto& textures = (*views)[slot];
				auto& report = grassReports[slot];
				report.Step(textures[0], a_reported(TextureFeedback::kSlots + slot), a_hidden);
				if (!textures[0])
					continue;
				const bool measured = a_feedback && report.Kept();
				NoteViews(a_sink, textures, measured ? std::min(floor, report.footprint) : floor, TextureStreaming::DemandKind::Visible);
			}
		}
	}

	void Demand(TextureStreaming::DemandSink& a_sink)
	{
		if (auto taken = FrameValues::Get().TakeSpheres(FrameValues::SphereReader::Streaming)) {
			spheres = std::move(taken);
			if (spheres->camera.valid) {
				shownCamera = spheres->camera;
				if (!shownCamera.worldHidden)
					worldCamera = shownCamera;
			}
		}

		const auto settings = TextureStreaming::GetSettings();
		const bool useDistance = settings.distance, useFeedback = settings.feedback;
		const float distanceScale = settings.distanceScale;
		const auto scene = LatestPublishedScene();
		// The next scene's objects have other bounds.
		if (!scene.tables)
			spheres.reset();
		if (!scene.tables || !scene.lookups || shownCamera.pixelsPerRadian <= 0.0f)
			return;
		const bool hidden = shownCamera.worldHidden;
		const auto& tables = *scene.tables;
		const auto& lookups = *scene.lookups;
		const std::size_t materials = std::min<std::size_t>(lookups.materials.size(), TextureFeedback::kSlots);
		footprints.assign(materials, {});
		materialReports.resize(materials);
		const std::size_t objects = useDistance && spheres ? std::min({ tables.objects.size(), tables.objectGeometry.size(), spheres->sphere.size(), spheres->owner.size() }) : 0;
		for (std::size_t slot = 0; slot < objects; ++slot) {
			// A slot whose row is another geometry's has no bound of this object's yet.
			if (!tables.objectGeometry[slot] || spheres->owner[slot] != tables.objectGeometry[slot])
				continue;
			if (tables.objects[slot].flags & (kObjectNoBindings | kObjectFree))
				continue;
			const auto material = tables.objects[slot].materialIndex;
			const auto& sphere = spheres->sphere[slot];
			if (material >= materials || sphere[3] <= 0.0f)
				continue;
			// An estimate for what reports is only a hint until it does.
			const bool blind = !useFeedback || !Reports(tables, tables.objects[slot]);
			const auto& camera = tables.objects[slot].flags & kObjectMapHidden ? worldCamera : shownCamera;
			const auto &eye = camera.eye, &forward = camera.forward;
			const float dx = sphere[0] - eye[0], dy = sphere[1] - eye[1], dz = sphere[2] - eye[2];
			const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
			// What reports needs no estimate there. Nothing else would ask for the textures of what doesn't.
			const bool inside = TextureStreaming::Policy::InsideSphere(distance, sphere[3]);
			if (inside && !blind)
				continue;
			const float footprint = TextureStreaming::Policy::FootprintForDistance(distance, sphere[3], camera.pixelsPerRadian, distanceScale);
			// Errs towards in view.
			const bool inView = blind && (inside || dx * forward[0] + dy * forward[1] + dz * forward[2] >= distance * camera.cosine - sphere[3]);
			auto& asked = inView ? footprints[material].visible : footprints[material].distance;
			asked = std::min(asked, footprint);
		}
		// Each material's and grass draw slot's report since the last tick. A report is a word of the copy's epoch or the one before: drawn in the 64
		// to 128 frames before the copy. A later copy that tore the read gives words of the next epoch, which count too.
		std::uint32_t epoch = 0, previous = 0, next = 0;
		bool fresh = false;
		const auto reportedBy = [&](std::size_t a_slot) -> std::optional<float> {
			const std::uint32_t word = fresh ? feedbackCopy[a_slot] : 0u, wordEpoch = word >> TextureFeedback::kEpochShift;
			if (!fresh || (wordEpoch != epoch && wordEpoch != previous && wordEpoch != next))
				return std::nullopt;
			return static_cast<float>(word & TextureFeedback::kValueMask) / TextureFeedback::kFootprintScale - TextureFeedback::kFootprintOffset;
		};
		const bool measuring = useFeedback && TextureFeedback::Ref();
		if (measuring) {
			fresh = TextureFeedback::ReadNewest([&](const std::uint32_t* a_words, std::uint32_t a_frame) {
				feedbackCopy.assign(a_words, a_words + TextureFeedback::kWords);
				epoch = TextureFeedback::EpochOf(a_frame);
				previous = epoch == 1 ? TextureFeedback::kLastEpoch : epoch - 1;
				next = epoch == TextureFeedback::kLastEpoch ? 1 : epoch + 1;
			});
			for (std::uint32_t material = 0; material < materials; ++material) {
				auto& asked = footprints[material];
				auto& report = materialReports[material];
				report.Step(lookups.materials[material].key.first, reportedBy(material), hidden);
				if (report.Kept())
					asked.visible = std::min(asked.visible, report.footprint);
			}
		}
		GrassDemand(a_sink, measuring, worldCamera.pixelsPerRadian, distanceScale, hidden, reportedBy);
		for (std::size_t material = 0; material < materials; ++material) {
			const auto& entry = lookups.materials[material];
			const auto note = [&](float a_footprint, TextureStreaming::DemandKind a_kind) {
				if (a_footprint == kNone)
					return;
				NoteViews(a_sink, entry.views, a_footprint, a_kind);
				NoteViews(a_sink, entry.featureViews, a_footprint, a_kind);
			};
			// A report replaces the estimates, which may ask for more than any surface shows.
			if (!useFeedback || !materialReports[material].Kept())
				note(footprints[material].distance, TextureStreaming::DemandKind::Distance);
			note(footprints[material].visible, TextureStreaming::DemandKind::Visible);
		}
	}
}
