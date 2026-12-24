// MaterialPort's snapshot capture, the capture queue's producer side, and Evaluate's dispatch to the vanilla port,
// the material contributors' chain and the material ports.

#include "SceneRenderer/Shading/MaterialPort.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/Materials.h"
#include "SceneRenderer/Shading/MaterialWrites.h"

#include "SceneRenderer/EngineAccess/Capture/LoadedCapture.h"
#include "SceneRenderer/EngineAccess/Capture/LoadedCheck.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "Snapshot/CopyGroup.h"

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/EngineReleases.h"
#include "SceneRenderer/Gpu/WriterPublish.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <span>
#include <utility>

namespace SceneRenderer::MaterialPort
{
	namespace
	{
		/** @brief Appends the textures the contributors keep beside a_material to the snapshot's bytes and to its texture fields. */
		void AppendOwnTextures(const RE::BSShaderMaterial& a_material, MaterialSnapshot& a_out, std::array<std::uint16_t, kMaxTextureFields>& a_fields,
			std::uint32_t& a_count, TextureOwners& a_owners)
		{
			const auto contributors = Extensions::MaterialContributorList();
			for (std::size_t c = 0; c < contributors.size(); ++c) {
				if (!contributors[c].textures)
					continue;
				std::array<const void*, Extensions::kFeatureTextureSlots> own{};
				const auto count = static_cast<std::uint32_t>(contributors[c].registers.size());
				a_owners[c] = contributors[c].textures(a_material, std::span(own).first(count));
				const std::uint32_t first = (a_out.size + 7u) & ~7u;
				const std::uint32_t end = first + count * static_cast<std::uint32_t>(sizeof(void*));
				if (!a_owners[c] || end > kMaxMaterialBytes || a_count + count > kMaxTextureFields)
					continue;
				std::memset(a_out.bytes.data() + a_out.size, 0, first - a_out.size);
				std::memcpy(a_out.bytes.data() + first, own.data(), end - first);
				a_out.size = end;
				a_out.ownTextures[c] = static_cast<std::uint16_t>(first);
				for (std::uint32_t i = 0; i < count; ++i)
					a_fields[a_count++] = static_cast<std::uint16_t>(first + i * sizeof(void*));
			}
		}
	}

	bool Capture(const RE::BSShaderMaterial& a_material, MaterialSnapshot& a_out, TextureOwners* a_owners)
	{
		Snapshot::CopyGroup::Touch("MaterialPort::Capture");
		a_out.key = &a_material;
		a_out.vtable = *reinterpret_cast<const void* const*>(&a_material);
		// A material contributor's class counts as Lighting's, with the contributor's size and texture fields.
		a_out.materialClass = Extensions::MaterialClassOf(a_out.vtable);
		// A material port's class, with the port's size and texture fields.
		a_out.port = a_out.materialClass ? std::uint8_t(0) : Extensions::PortOfVtable(a_out.vtable);
		const auto& port = Extensions::MaterialPorts()[a_out.port];
		// A port has no Lighting material feature. A property-snapshot port's object is a property, whose vtable has no GetFeature.
		a_out.feature = a_out.port ? 0u : static_cast<std::uint32_t>(a_material.GetFeature());
		a_out.size = a_out.materialClass ? Extensions::MaterialClassBytes(a_out.materialClass, a_material) : a_out.port ? port.materialBytes : VanillaClassSize(a_material);
		a_out.textureCount = 0;
		a_out.ownTextures = {};
		if (!a_out.size || a_out.size > kMaxMaterialBytes)
			return false;
		std::memcpy(a_out.bytes.data(), static_cast<const void*>(&a_material), a_out.size);
		std::array<std::uint16_t, kMaxTextureFields> fields{};
		std::uint32_t count = 0;
		if (a_out.materialClass)
			Extensions::MaterialClassTextureFields(a_out.materialClass, a_material, fields.data(), count);
		else if (a_out.port)
			for (std::size_t i = 0; i < port.textureFields.size() && count < kMaxTextureFields; ++i)
				fields[count++] = port.textureFields[i];
		else
			VanillaTextureFields(a_material, fields.data(), count);
		// Held at least until their views are read below.
		TextureOwners owners;
		if (!a_out.materialClass && !a_out.port)
			AppendOwnTextures(a_material, a_out, fields, count, owners);
		for (std::uint32_t i = 0; i < count && i < kMaxTextureFields; ++i)
			a_out.textures[a_out.textureCount++] = { fields[i], ViewOf(a_out.At<const void*>(fields[i])) };
		if (a_owners)
			*a_owners = std::move(owners);
		return true;
	}

	namespace
	{
		std::atomic<std::uint32_t> foreignVtables{ 0 };

		/** @brief Whether a_vtable lies in a loaded module's image. A freed material's first word usually does not. */
		bool VtableInImage(const void* a_vtable)
		{
			// The executable's vtables are in its .rdata, checked without a system call.
			static const auto [exeStart, exeEnd] = [] {
				const auto rdata = REL::Module::get().segment(REL::Segment::rdata);
				return std::pair{ rdata.address(), rdata.address() + rdata.size() };
			}();
			const auto at = reinterpret_cast<std::uintptr_t>(a_vtable);
			if (at >= exeStart && at < exeEnd)
				return true;
			MEMORY_BASIC_INFORMATION info{};
			return ::VirtualQuery(a_vtable, &info, sizeof(info)) == sizeof(info) && info.State == MEM_COMMIT && info.Type == MEM_IMAGE;
		}

		/**
		 * @brief Whether a_material's vtable lies outside every module, which means it was freed. Checked before its count is touched, so
		 * no count is ever written into freed memory. Each thread remembers its last good vtable, which skips the system call.
		 */
		bool Freed(const RE::BSShaderMaterial* a_material)
		{
			thread_local const void* t_good = nullptr;
			const void* vtable = *reinterpret_cast<const void* const*>(a_material);
			if (vtable == t_good)
				return false;
			if (!VtableInImage(vtable))
				return true;
			t_good = vtable;
			return false;
		}

		/** @brief Logs the first few freed materials. Outside the material database's lock. */
		void NoteFreed(const RE::BSShaderMaterial* a_material, const void* a_vtable)
		{
			if (foreignVtables.fetch_add(1, std::memory_order_relaxed) < 8)
				logger::error("[DCLF] material capture: material {:p} has vtable {:p} outside any module (freed while a property still named it) on thread {}; "
							  "no count taken, skipped",
					static_cast<const void*>(a_material), a_vtable, ::GetCurrentThreadId());
		}

		/** @brief Takes one count at +0x8 unless it is zero, as for a material still being built. Call only on a material not Freed. */
		bool TakeCount(RE::BSShaderMaterial* a_material)
		{
			auto* count = reinterpret_cast<volatile LONG*>(reinterpret_cast<std::byte*>(a_material) + 0x8);
			for (LONG now = *count;;) {
				if (now <= 0)
					return false;
				const LONG seen = InterlockedCompareExchange(count, now + 1, now);
				if (seen == now)
					return true;
				now = seen;
			}
		}
	}

	void PushHeldCapture(RE::BSShaderMaterial* a_referenced)
	{
		if (!a_referenced)
			return;
		const SceneCapture::SequenceHold hold;
		captures.Push(HoldSnapshot(a_referenced, SceneCapture::NextSequence()));
	}

	std::unique_ptr<HeldSnapshot> HoldSnapshot(RE::BSShaderMaterial* a_referenced, std::uint64_t a_sequence)
	{
		// The reference was taken only after the vtable check (TakeMaterial, PushCapture), so the material is alive here.
		auto held = std::make_unique<HeldSnapshot>();
		held->reference = a_referenced;
		held->sequence = a_sequence;
		WriterPublish::NoteTexcoords(a_referenced);
		Capture(*a_referenced, held->snapshot, &held->owners);  // uncovered, so the scene work keeps it native by its reason
		for (std::uint32_t i = 0; i < held->snapshot.textureCount; ++i) {
			auto& field = held->snapshot.textures[i];
			// A texture with no renderer texture yet: its load gives the held capture its view (MaterialWrites::textureLoads).
			if (const auto* texture = held->snapshot.At<const void*>(field.offset); texture && !field.view) {
				MaterialWrites::WatchTextureLoad(texture);
				field.view = ViewOf(texture);
			}
			held->views[i].copy_from(field.view);
		}
		return held;
	}

	void PushCapture(const RE::BSShaderMaterial* a_material)
	{
		if (!a_material)
			return;
		LoadedCapture::NoteWrite(a_material);
		if (LoadedCheck::On())
			LoadedCheck::NoteMaterial(a_material);
		// Take a count only on an owned material. One still being built has count 0 and is captured later by its attach or a request.
		auto* material = const_cast<RE::BSShaderMaterial*>(a_material);
		if (Freed(material)) {
			NoteFreed(material, *reinterpret_cast<const void* const*>(material));
			return;
		}
		if (TakeCount(material)) {
			WriterPublish::HoldTexcoords(material);
			PushHeldCapture(material);
		}
	}

	RE::BSShaderMaterial* TakeReference(const RE::BSShaderMaterial* a_material)
	{
		auto* material = const_cast<RE::BSShaderMaterial*>(a_material);
		if (!material || Freed(material) || !TakeCount(material))
			return nullptr;
		WriterPublish::HoldTexcoords(material);
		return material;
	}

	bool NamesMaterial(const RE::BSShaderProperty& a_property)
	{
		static const bool any = Extensions::AnyPortSnapshotsProperty();
		return !any || !Extensions::PortSnapshotsProperty(Extensions::PortOfRtti(const_cast<RE::BSShaderProperty&>(a_property).GetRTTI()));
	}

	TakenMaterial TakeMaterial(const RE::BSShaderProperty& a_property, const RE::BSShaderMaterial* a_expected)
	{
		static auto* lock = reinterpret_cast<RE::BSSpinLock*>(REL::Offset(Engine::Address::kMaterialDatabaseLock).address());
		TakenMaterial taken;
		const void* vtable = nullptr;
		// A property-snapshot port's key is the property: the caller holds it alive, and the database lock guards only materials.
		if (!NamesMaterial(a_property)) {
			taken.material = reinterpret_cast<RE::BSShaderMaterial*>(&const_cast<RE::BSShaderProperty&>(a_property));
			if (!a_expected || taken.material == a_expected)
				taken.referenced = TakeCount(taken.material);
			if (taken.referenced)
				WriterPublish::HoldTexcoords(taken.material);
			return taken;
		}
		{
			RE::BSSpinLockGuard guard(*lock);
			taken.material = a_property.material;
			if (taken.material && (!a_expected || taken.material == a_expected)) {
				// A freed material is detected before its count is touched, never by writing to it.
				taken.freed = Freed(taken.material);
				if (taken.freed)
					vtable = *reinterpret_cast<const void* const*>(taken.material);
				else
					taken.referenced = TakeCount(taken.material);
			}
		}
		if (taken.freed)
			NoteFreed(taken.material, vtable);
		if (taken.referenced)
			WriterPublish::HoldTexcoords(taken.material);
		return taken;
	}

	void ReleaseTaken(RE::BSShaderMaterial* a_referenced)
	{
		if (!a_referenced)
			return;
		WriterPublish::ReleaseTexcoords(a_referenced);
		// A property-snapshot port's key is a property (MaterialPortRules::propertySnapshot): an NiRefObject, not a database material.
		// Its last release runs the engine's destructor, so the count goes to the engine lane, which lets go of it on the main thread.
		// The NiPointer takes its own count first, so dropping the held one here never reaches zero.
		if (Extensions::PortSnapshotsProperty(Extensions::PortOfVtable(*reinterpret_cast<const void* const*>(a_referenced)))) {
			RE::NiPointer<RE::NiRefObject> property(reinterpret_cast<RE::NiRefObject*>(a_referenced));
			property->DecRefCount();
			EngineReleases::Push(std::move(property));
			return;
		}
		using Release = void(void*, RE::BSShaderMaterial*);
		static REL::Relocation<Release*> release{ REL::Offset(Engine::Address::kMaterialRelease) };
		static REL::Relocation<void**> manager{ REL::Offset(Engine::Address::kMaterialManager) };
		release(*manager, a_referenced);
	}

	bool PushCaptureOf(const RE::BSShaderProperty& a_property, const RE::BSShaderMaterial* a_expected)
	{
		const auto taken = TakeMaterial(a_property, a_expected);
		if (!taken.referenced)
			return false;
		PushHeldCapture(taken.material);
		return true;
	}

	SnapshotChange SnapshotChangeOf(const MaterialSnapshot& a_held, const MaterialSnapshot& a_new)
	{
		// The reference count at +0x8, then the fields, with the frame-owned bytes compared apart from the rest.
		constexpr std::size_t kCount = 0x8, kFields = 0xc;
		if (a_held.key != a_new.key || a_held.vtable != a_new.vtable || a_held.feature != a_new.feature || a_held.materialClass != a_new.materialClass ||
			a_held.port != a_new.port || a_held.size != a_new.size || a_held.textureCount != a_new.textureCount)
			return SnapshotChange::Fields;
		for (std::uint32_t i = 0; i < a_new.textureCount && i < kMaxTextureFields; ++i)
			if (a_held.textures[i].offset != a_new.textures[i].offset || a_held.textures[i].view != a_new.textures[i].view)
				return SnapshotChange::Fields;
		const std::size_t size = std::min<std::size_t>(a_new.size, kMaxMaterialBytes);
		if (std::memcmp(a_held.bytes.data(), a_new.bytes.data(), std::min(kCount, size)) != 0)
			return SnapshotChange::Fields;
		if (size <= kFields)
			return SnapshotChange::None;
		const auto* held = a_held.bytes.data() + kFields;
		const auto* now = a_new.bytes.data() + kFields;
		if (Extensions::DifferOutsideFrameSpans(a_new.port, held, now, kFields, size))
			return SnapshotChange::Fields;
		return Extensions::DifferInFrameSpans(a_new.port, held, now, kFields, size) ? SnapshotChange::Transforms : SnapshotChange::None;
	}

	FrameComponentsWitness WitnessOf(const VanillaFrame& a_vanilla, const HookFrame& a_hook, const Extensions::MaterialContributorSamples& a_contributors)
	{
		// Each value as the port reads it: a byte as a bit, a float by its bits, and values written only under a flag as zero while it is off.
		// The character light's target counts by class (unbound, bound or failed), not by index, which alternates frame to frame.
		FrameComponentsWitness w;
		std::size_t at = 0;
		auto put = [&](std::uint32_t a_word) { w.words[at++] = a_word; };
		auto bits = [](float a_value) { return std::bit_cast<std::uint32_t>(a_value); };
		auto targetClass = [](std::int32_t a_target, std::uint32_t a_count) { return a_target < 0 ? 0u : static_cast<std::uint32_t>(a_target) < a_count ? 1u : 2u; };
		const auto& v = a_vanilla;
		put(std::uint32_t(v.sampled) | std::uint32_t(v.shaderKnown) << 1 | std::uint32_t(v.lodTexParamsZ != 0) << 2 | std::uint32_t(v.landSnowZ != 0) << 3 |
			std::uint32_t(v.ambientSpecularWritten) << 4 | std::uint32_t(v.snowRimW != 0) << 5 | std::uint32_t(v.fullBright != 0) << 6 | std::uint32_t(v.plainSnowSparkle) << 7 |
			targetClass(v.characterLightTarget, VanillaRenderTargets()) << 8 | std::uint32_t(v.techniqueByte12) << 16 | std::uint32_t(v.techniqueByte7) << 24);
		put(static_cast<std::uint32_t>(v.landSnowDivisor));
		for (const float c : v.ambientSpecular)
			put(v.ambientSpecularWritten ? bits(c) : 0u);
		for (const float c : v.snowRim)
			put(bits(c));
		for (const float c : v.characterLight)
			put(v.fullBright ? bits(c) : 0u);
		const auto& h = a_hook;
		put(std::uint32_t(h.characterLightEnabled) << 2 | targetClass(h.characterLightTarget, kHookRenderTargets) << 4 | std::uint32_t(h.techniqueByte12) << 16 |
			std::uint32_t(h.techniqueByte7) << 24);
		for (const float c : h.characterLightParams)
			put(h.characterLightEnabled ? bits(c) : 0u);
		// Which contributors run, then their own words. Advanced Skin's keys are its table's identity, shared between frames while unchanged.
		put(a_contributors.ActiveBits());
		for (const std::uint32_t word : a_contributors.words)
			put(word);
		return w;
	}

	namespace
	{
		/** @brief Render thread. References on the frame's views. Reuses the last hold while they are the same. */
		std::shared_ptr<const FrameViewHold> HoldFrameViews(const MaterialFrame& a_frame)
		{
			static std::shared_ptr<const FrameViewHold> last;
			std::vector<ID3D11ShaderResourceView*> views;
			auto add = [&](ID3D11ShaderResourceView* a_view) {
				if (a_view)
					views.push_back(a_view);
			};
			add(a_frame.vanilla.envMaskDefaultView);
			for (auto* view : a_frame.vanilla.worldMapOverlayViews)
				add(view);
			for (auto* view : a_frame.vanilla.renderTargetViews)
				add(view);
			for (auto* view : a_frame.hook.renderTargetViews)
				add(view);
			add(a_frame.hook.defaultBlackView);
			add(a_frame.hook.defaultWhiteView);
			add(a_frame.hook.defaultNormalMapView);
			std::vector<std::shared_ptr<const void>> contributors;
			for (const auto& sample : a_frame.contributors.contributors)
				if (sample.held)
					contributors.push_back(sample.held);
			const auto same = [](const winrt::com_ptr<ID3D11ShaderResourceView>& a_held, ID3D11ShaderResourceView* a_view) { return a_held.get() == a_view; };
			if (last && std::equal(last->views.begin(), last->views.end(), views.begin(), views.end(), same) && last->contributors == contributors)
				return last;
			auto hold = std::make_shared<FrameViewHold>();
			hold->views.resize(views.size());
			for (std::size_t i = 0; i < views.size(); ++i)
				hold->views[i].copy_from(views[i]);
			hold->contributors = std::move(contributors);
			last = std::move(hold);
			return last;
		}
	}

	MaterialFrame SampleFrame()
	{
		MaterialFrame frame{ SampleVanillaFrame(), SampleHookFrame() };
		// The contributors after the hook frame, since Advanced Skin's table resolves against its default black view.
		Extensions::SampleMaterialContributors(frame.hook, frame.contributors);
		frame.components = WitnessOf(frame.vanilla, frame.hook, frame.contributors);
		frame.held = HoldFrameViews(frame);
		return frame;
	}

	bool Evaluate(const MaterialSnapshot& a_snapshot, std::uint32_t a_passDescriptor, const MaterialFrame& a_frame, MaterialRecord& a_out)
	{
		// A material port's material belongs to its shader, which no Community Shaders hook touches.
		if (a_snapshot.port)
			return Extensions::EvaluatePort(a_snapshot.port, a_snapshot, a_passDescriptor, a_frame, a_out);
		// The hooks' chain: After contributors around the Replace around vanilla. A Replace hands back passes it does not draw.
		// An After contributor whose input is not ready makes the material uncovered for now.
		const Extensions::MaterialContributorInputs inputs{ a_snapshot, a_snapshot.materialClass, a_passDescriptor, a_frame.hook, a_frame.contributors };
		const auto outcome = Extensions::EvaluateReplace(inputs, a_out);
		const bool covered = outcome == Api::MaterialOutcome::Made ||
		                     (outcome == Api::MaterialOutcome::HandBack && EvaluateVanilla(a_snapshot, a_passDescriptor, a_frame.vanilla, a_out));
		if (!covered || Extensions::MaterialRetryable(inputs))
			return false;
		Extensions::EvaluateAfter(inputs, a_out);
		return true;
	}
}
