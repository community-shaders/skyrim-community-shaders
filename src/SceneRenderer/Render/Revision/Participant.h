#pragma once

#include "SceneRenderer/Gpu/ShapeFields.h"
#include "SceneRenderer/Render/Payload/MainBuild.h"
#include "Utils/Hash.h"

// The scene revision participants, one per ShapeKind, always called in that order.

namespace SceneRenderer
{
	/** @brief One revision make, with what the main participant's requirements pass on to the others. */
	struct RevisionMake
	{
		ImplProducer& producer;
		const ScenePublication& publication;
		const SceneTables& tables;
		const Lookups& lookups;
		const PipelineCatalog* catalog = nullptr;
		IndirectState indirect;
		std::array<FamilyPipelines, Extensions::kDrawFamilies> familyPipelines;
		std::array<bool, Extensions::kDrawFamilies> familyOn{};
		std::array<bool, kViews> viewOn{};
		std::array<ZBucketPlan, 2> zPlans;
		std::shared_ptr<const PlainBucketPlan> plainPlan;
		std::array<std::vector<LatchedCopy>, 2> mainLatched;
		std::array<ViewPlan, kViews> viewPlans;
		// Over the pipeline slot lookups that the requirements and shapes read.
		std::uint64_t lookupsWitness = 0;
	};

	namespace Draws
	{
		/** @brief Requires nothing for empty a_copies. */
		void RequireLatchedBlock(GrowthBuild& a_build, LatchHandle a_latch, const std::vector<LatchedCopy>& a_copies);

		inline void MixWitness(std::uint64_t& a_hash, std::uint64_t a_value)
		{
			a_hash = (a_hash ^ a_value) * Util::Fnv1a::kPrime;
			a_hash ^= a_hash >> 29;
		}

		struct ShapesKeyMixer
		{
			std::uint64_t key = Util::Fnv1a::kOffset;
			void Mix(std::uint64_t a_value) { MixWitness(key, a_value); }
			void Ptr(const void* a_pointer) { Mix(reinterpret_cast<std::uintptr_t>(a_pointer)); }
			template <class T>
			void Raw(const T& a_value)
			{
				static_assert(std::is_trivially_copyable_v<T>);
				std::array<std::byte, (sizeof(T) + 7) / 8 * 8> bytes{};
				std::memcpy(bytes.data(), &a_value, sizeof(T));
				for (std::size_t b = 0; b < bytes.size(); b += 8) {
					std::uint64_t word;
					std::memcpy(&word, bytes.data() + b, 8);
					Mix(word);
				}
			}
			/** @brief A shape part's fields (ShapeFields.h), so the key moves with everything the kept shape is compared by. */
			template <HasShapeFields Shape>
			void Fields(const Shape& a_shape)
			{
				std::apply([this](const auto&... a_field) { (Field(a_field), ...); }, a_shape.Fields());
			}

		private:
			template <FieldUse Use, class T>
			void Field(const ShapeField<Use, T>& a_field)
			{
				if constexpr (Use == FieldUse::KeyOnly)
					Ptr(a_field.value.get());
				else if constexpr (Use == FieldUse::Compared) {
					if constexpr (requires { a_field.value.get(); })
						Ptr(a_field.value.get());
					else
						Raw(a_field.value);
				}
			}
		};
	}

	/** @brief What a participant builds its payload from ahead of the frame, and the publication it goes into. */
	struct AheadBuild
	{
		ImplSnapshotBuilder::DrawPublication& out;
		const AheadInputs& inputs;
		const ResourceAddresses* shadow = nullptr;  // null when the publication gets no shadow payload
		const SceneTables& tables;
		const Lookups& lookups;
		std::uint32_t generation = 0, frame = 0;
		ResidentRegion& mainRegion;
	};

	class RevisionParticipant
	{
	public:
		/** @brief Requires the buffers and latch layout this kind's shapes need. Views run last because they read the main layout. */
		virtual void RequireSequences(RevisionMake& a_make, GrowthBuild& a_build) = 0;
		/** @brief Runs after every participant's RequireSequences. */
		virtual void RequireLatched(RevisionMake&, GrowthBuild&) {}
		/** @brief Between the seal and the shapes key, for example to note a bound the shapes outgrew. */
		virtual void NoteSealed(RevisionMake&) {}
		virtual void MixShapesKey(const RevisionMake& a_make, Draws::ShapesKeyMixer& a_mixer) const = 0;
		virtual void MakeShapes(RevisionMake& a_make, const NamedVersions& a_sealed, const MainLayout& a_layout) = 0;
		/** @brief Render thread. */
		virtual void PostInputs(RevisionInputs&) {}
		/** @brief Render thread, before each post and at frame start. Writes in place, without allocating when nothing changed. */
		virtual void UpdateAheadInputs(AheadInputs&) {}
		/** @brief The part that needs no main build. It runs beside that build, so it must not touch mainRegion or write into a_build.out. */
		virtual void BuildPayloadShared(const AheadBuild&) {}
		/** @brief After the main build and BuildPayloadShared. */
		virtual void BuildPayload(const AheadBuild&) {}

	protected:
		~RevisionParticipant() = default;
	};
}
