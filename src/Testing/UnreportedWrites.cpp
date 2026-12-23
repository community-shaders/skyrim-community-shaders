// The test runner's "unreported-writes" command: finds the stores a plugin makes into attached 3D without an engine setter, and can
// report them through SceneWriterFramework as the plugin itself should. It compares each object with its state at the last sample: the
// hidden bit, the vertex and index buffers of its renderer data and skin partitions, and a dynamic shape's positions. A run that logs
// the stores shows what a plugin writes. A shape hidden and shown again within one frame looks unchanged, so a buffer swap reports
// the hidden bit with it. The "face-push" command moves a head shape's positions as a plugin that deforms hair does. A run that also reports them shows whether DCLF draws the plugin's work once it is told.
// Release builds (CS_RELEASE_PROFILE) have none of it.
#include "Testing/Internal.h"

#if !defined(CS_RELEASE_PROFILE)

#	include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"

#	include <unordered_map>

namespace Testing
{
	namespace
	{
		struct State
		{
			bool hidden = false;
			std::uint64_t vertices = 0;   // the vertex buffers' addresses, hashed
			std::uint64_t indices = 0;    // the index buffers' addresses, hashed
			std::uint64_t positions = 0;  // a dynamic shape's positions, hashed
			std::uint32_t sample = 0;
		};

		struct Watch
		{
			std::uint32_t framesLeft = 0;
			std::uint32_t sample = 0;
			float radius = 0.0f;  // 0: the player's own 3D; otherwise the references this near
			bool report = false;
			std::uint32_t logged = 0;
			std::uint32_t hidden = 0, buffers = 0, positions = 0;
			std::unordered_map<const RE::NiAVObject*, State> objects;
		};
		// The main thread owns it. framesLeft is also read by the step clock's thread.
		Watch g_watch;

		void Mix(std::uint64_t& a_hash, std::uint64_t a_value)
		{
			a_hash = (a_hash ^ a_value) * 0x100000001B3ull;
		}

		State Read(const RE::NiAVObject& a_object)
		{
			State out;
			out.hidden = a_object.GetFlags().any(RE::NiAVObject::Flag::kHidden);
			auto* geometry = const_cast<RE::NiAVObject&>(a_object).AsGeometry();
			if (!geometry)
				return out;
			const auto& data = geometry->GetGeometryRuntimeData();
			const auto add = [&](const RE::BSGraphics::TriShape* a_shape) {
				if (!a_shape)
					return;
				Mix(out.vertices, reinterpret_cast<std::uintptr_t>(a_shape->vertexBuffer));
				Mix(out.indices, reinterpret_cast<std::uintptr_t>(a_shape->indexBuffer));
			};
			add(data.rendererData);
			if (const auto* partition = data.skinInstance ? data.skinInstance->skinPartition.get() : nullptr)
				for (std::uint32_t i = 0; i < partition->numPartitions; ++i)
					add(partition->partitions[i].buffData);
			if (auto* dynamic = geometry->AsDynamicTriShape()) {
				auto& shape = dynamic->GetDynamicTrishapeRuntimeData();
				const RE::BSSpinLockGuard guard(shape.lock);
				const auto* words = static_cast<const std::uint32_t*>(shape.dynamicData);
				for (std::uint32_t i = 0; words && i < shape.dataSize / 4; ++i)
					Mix(out.positions, words[i]);
			}
			return out;
		}

		void Visit(RE::NiAVObject* a_object, const SWF_Api* a_api)
		{
			if (!a_object)
				return;
			auto& w = g_watch;
			State now = Read(*a_object);
			now.sample = w.sample;
			auto [it, added] = w.objects.try_emplace(a_object, now);
			if (!added) {
				const State before = std::exchange(it->second, now);
				const bool hidden = before.hidden != now.hidden;
				const bool buffers = before.vertices != now.vertices || before.indices != now.indices;
				const bool positions = before.positions != now.positions;
				w.hidden += hidden;
				w.buffers += buffers;
				w.positions += positions;
				if ((hidden || buffers || positions) && w.logged < 60) {
					++w.logged;
					logger::info("[TEST] unreported-writes {}: '{}' under '{}':{}{}{}{}", w.sample, a_object->name.c_str(),
						a_object->parent ? a_object->parent->name.c_str() : "", hidden ? (now.hidden ? " hidden" : " shown") : "",
						before.vertices != now.vertices ? " vertex buffer" : "", before.indices != now.indices ? " index buffer" : "", positions ? " positions" : "");
				}
				if (w.report && a_api) {
					if (hidden || buffers)
						a_api->NotifyWritten(a_object, SWF_FIELD_HIDDEN);
					if (buffers || positions) {
						auto* const geometry = a_object->AsGeometry();
						const bool ownMesh = !positions && geometry && !geometry->GetGeometryRuntimeData().skinInstance;
						a_api->NotifyWritten(a_object, ownMesh ? SWF_FIELD_MESH : SWF_FIELD_SKIN);
					}
				}
			}
			if (auto* node = a_object->AsNode())
				for (auto& child : node->GetChildren())
					Visit(child.get(), a_api);
		}

		void Sample()
		{
			auto& w = g_watch;
			++w.sample;
			const auto* api = SceneRenderer::SceneWriter::Api();
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* tes = RE::TES::GetSingleton();
			if (!player || !tes)
				return;
			if (w.radius > 0.0f)
				tes->ForEachReferenceInRange(player, w.radius, [&](RE::TESObjectREFR* a_reference) {
					if (a_reference && !a_reference->As<RE::Actor>())
						Visit(a_reference->Get3D(), api);
					return RE::BSContainer::ForEachResult::kContinue;
				});
			else
				Visit(player->Get3D(false), api);
			std::erase_if(w.objects, [&](const auto& a_entry) { return a_entry.second.sample != w.sample; });
			if (std::atomic_ref(w.framesLeft).load(std::memory_order_relaxed) == 0)
				logger::info("[TEST] unreported-writes: {} samples, {} hidden flips, {} buffer swaps, {} position changes{}", w.sample, w.hidden, w.buffers, w.positions,
					w.report ? ", all reported" : "");
		}

		/** @brief <frames>,<player|radius>[,report] */
		bool Start(const std::string& a_arg, std::string& a_error)
		{
			std::uint32_t frames = 0;
			char where[16]{}, mode[16]{};
			const int read = std::sscanf(a_arg.c_str(), "%u,%15[^,],%15s", &frames, where, mode);
			const float radius = std::string_view(where) == "player" ? 0.0f : std::strtof(where, nullptr);
			if (read < 2 || !frames || (read == 3 && std::string_view(mode) != "report") || (std::string_view(where) != "player" && radius <= 0.0f)) {
				a_error = fmt::format("'{}' is not <frames>,<player|radius>[,report]", a_arg);
				return false;
			}
			AddTask([frames, radius, report = read == 3] {
				g_watch = {};
				g_watch.radius = radius;
				g_watch.report = report;
				std::atomic_ref(g_watch.framesLeft).store(frames, std::memory_order_relaxed);
			});
			return true;
		}
	}

	namespace
	{
		struct Push
		{
			std::uint32_t framesLeft = 0;
			std::string name;
			float units = 0.0f;
			bool report = false;
			std::uint32_t written = 0;
			std::vector<float> last;  // what the last push stored
		};
		// The main thread owns it. framesLeft is also read by the step clock's thread.
		Push g_push;

		/** @brief Raises the shape's positions, unless they still hold the last push. */
		void PushFace()
		{
			auto& p = g_push;
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* head = player ? player->GetFaceNodeSkinned() : nullptr;
			auto* object = head ? head->GetObjectByName(p.name) : nullptr;
			auto* geometry = object ? object->AsGeometry() : nullptr;
			auto* dynamic = geometry ? geometry->AsDynamicTriShape() : nullptr;
			if (!dynamic) {
				logger::warn("[TEST] face-push: no dynamic shape '{}' on the player's head", p.name);
				std::atomic_ref(p.framesLeft).store(0, std::memory_order_relaxed);
				return;
			}
			auto& shape = dynamic->GetDynamicTrishapeRuntimeData();
			{
				const RE::BSSpinLockGuard guard(shape.lock);
				auto* values = static_cast<float*>(shape.dynamicData);
				const std::size_t count = values ? shape.dataSize / 4 : 0;
				if (!count || (p.last.size() == count && std::memcmp(p.last.data(), values, count * 4) == 0))
					return;
				for (std::size_t i = 2; i < count; i += 4)
					values[i] += p.units;
				shape.frameCount = 0;
				p.last.assign(values, values + count);
			}
			++p.written;
			if (const auto* api = SceneRenderer::SceneWriter::Api(); api && p.report)
				api->NotifyWritten(geometry, SWF_FIELD_SKIN);
			if (p.framesLeft == 0)
				logger::info("[TEST] face-push '{}': {} pushes{}", p.name, p.written, p.report ? ", all reported" : "");
		}

		/** @brief <frames>,<shape>,<units>[,report] */
		bool StartPush(const std::string& a_arg, std::string& a_error)
		{
			std::uint32_t frames = 0;
			char name[64]{}, mode[16]{};
			float units = 0.0f;
			const int read = std::sscanf(a_arg.c_str(), "%u,%63[^,],%f,%15s", &frames, name, &units, mode);
			if (read < 3 || !frames || (read == 4 && std::string_view(mode) != "report")) {
				a_error = fmt::format("'{}' is not <frames>,<shape>,<units>[,report]", a_arg);
				return false;
			}
			AddTask([frames, shape = std::string(name), units, report = read == 4] {
				g_push = { .name = shape, .units = units, .report = report };
				std::atomic_ref(g_push.framesLeft).store(frames, std::memory_order_relaxed);
			});
			return true;
		}
	}

	void RegisterUnreportedWritesCommand()
	{
		RegisterCommand("unreported-writes", Start);
		RegisterCommand("face-push", StartPush);
	}

	void TickUnreportedWrites()
	{
		if (std::atomic_ref(g_push.framesLeft).load(std::memory_order_relaxed) != 0)
			AddTask([] {
				if (g_push.framesLeft == 0)
					return;
				std::atomic_ref(g_push.framesLeft).fetch_sub(1, std::memory_order_relaxed);
				PushFace();
			});
		// A stale read costs one queued task that does nothing.
		if (std::atomic_ref(g_watch.framesLeft).load(std::memory_order_relaxed) == 0)
			return;
		AddTask([] {
			if (g_watch.framesLeft == 0)
				return;
			std::atomic_ref(g_watch.framesLeft).fetch_sub(1, std::memory_order_relaxed);
			Sample();
		});
	}
}

#endif
