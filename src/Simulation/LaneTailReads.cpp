// The overlapped tail's reads of the frame-delta globals: the read sites by function and runtime, the scan that finds and
// counts them, and the code caves that send each read to the lane step's copy while an overlapped step runs.

#include "Simulation/Lane.h"
#include "Simulation/LaneInternal.h"
#include "Simulation/Physics.h"

#include "RenderGraph/Engine/CodeCheck.h"
#include "RenderGraph/Fatal.h"

#include <array>
#include <cstring>
#include <vector>

namespace Simulation::Lane
{
	namespace detail
	{
		namespace Tail
		{
			// ---- the frame-delta reads inside the tail ----
			//
			// The tail's code reads BSTimer.delta, Main::QFrameAnimTime and the Havok world's frame delta and step time live (rw-b5b 3.5,
			// and the CS_SIM_LANE_WATCH watch). Each read, `movss` or `subss xmmN, [rip+global]`, becomes a jump to a cave: on any thread but the
			// main one, while an overlapped step runs, it reads the lane step's copy; otherwise the global. Main-only passes
			// write their own deltas into the globals while the tail runs (their UpdateTimeManager calls bhkWorld::SetFrameDelta too).
			CaveState g_cave;
			std::uint32_t g_cavesPatched = 0;
		}
	}

	namespace detail::Tail
	{
		namespace
		{
			struct ReadSite
			{
				int se, ae;              // the function
				std::uint32_t limit;     // bytes scanned from its start
				Copy copy;               // the global it reads
				std::uint32_t expected;  // reads of the global in that range, SE and AE alike
			};
			// The read sites in AE and SE (rw-b5c.md, race 5).
			constexpr std::array<ReadSite, 9> kReadSites{ {
				{ 18716, 19206, 0x40, kAnimCopy, 1 },    // UpdateParticleSystemManagerJob (Particles, list 5)
				{ 40367, 41381, 0x200, kDeltaCopy, 1 },  // the actor world pass job's body (Non render-safe AI, list 6)
				{ 26417, 26998, 0x180, kDeltaCopy, 2 },  // BSFaceGenNiNode's update (heads, inside the world pass)
				{ 18467, 18898, 0x80, kDeltaCopy, 1 },   // the references' movement (Ref movement, list 5)
				{ 42527, 43690, 0x240, kDeltaCopy, 1 },  // the ragdoll controller's sync (lists 4 and 6)
				{ 38459, 39457, 0xE0, kDeltaCopy, 4 },   // Actor::UpdateNonRenderSafe's movement helper (Non render-safe AI, list 6)
				{ 77036, 78910, 0x60, kHavokCopy, 1 },   // bhkBlendCollisionObject::Func43, the keyframed bodies' drive (the world pass)
				{ 76268, 78100, 0x340, kStepCopy, 1 },   // a keyframed body's move to its node (the world pass): velocity over the step time
				{ 29618, 30450, 0x80, kDeltaCopy, 1 },   // the path manager's timer (Path update, list 5): subss
			} };

			// Async (havokasync.md): the step itself and Cell animations run beside main passes, whose UpdateTimeManager rewrites the Havok
			// time globals and QFrameAnimTime. Patched only with async; a count that differs is fatal.
			struct AsyncReadSite
			{
				int se, ae;
				std::uint32_t limitSe, limitAe;  // the function's length
				Copy copy;
				std::uint32_t expectedSe, expectedAe;
			};
			constexpr std::array<AsyncReadSite, 3> kAsyncReadSites{ {
				{ 76018, 77851, 0x671, 0x82E, kStepCopy, 4, 4 },      // the step (bhkWorld slot 0x32): the time it advances
				{ 76018, 77851, 0x671, 0x82E, kStepSizeCopy, 5, 6 },  // and its psi-step size (one of them an addss)
				{ 38111, 39067, 0xC0, 0xC0, kAnimCopy, 1, 1 },        // Cell animations' QFrameAnimTime argument
			} };

			/** @brief `movss`, `addss` or `subss xmmN, [rip+disp32]` at a_at, reading a_global: its length (8 or 9), else 0. */
			std::uint32_t ReadsGlobal(std::uintptr_t a_at, const void* a_global)
			{
				const auto* b = reinterpret_cast<const std::uint8_t*>(a_at);
				if (b[0] != 0xF3)
					return 0;
				std::uint32_t i = 1;
				if ((b[i] & 0xF0) == 0x40) {
					if (b[i] & 0x0B)  // only REX.R (the register) may be set
						return 0;
					++i;
				}
				if (b[i] != 0x0F || (b[i + 1] != 0x10 && b[i + 1] != 0x58 && b[i + 1] != 0x5C) || (b[i + 2] & 0xC7) != 0x05)
					return 0;
				const auto length = i + 7;
				const auto target = a_at + length + static_cast<std::intptr_t>(*reinterpret_cast<const std::int32_t*>(a_at + i + 3));
				return target == reinterpret_cast<std::uintptr_t>(a_global) ? length : 0;
			}

			/** @brief The cave for one read: the copy or the global into the same register, then back after the read. */
			std::vector<std::uint8_t> CaveCode(std::uintptr_t a_site, std::uint32_t a_length, Copy a_copy, const void* a_global)
			{
				const auto* b = reinterpret_cast<const std::uint8_t*>(a_site);
				const bool rex = b[1] != 0x0F;
				const std::uint8_t opcode = b[rex ? 3 : 2];
				const std::uint8_t modrm = b[rex ? 4 : 3];
				std::vector<std::uint8_t> c;
				const auto imm64 = [&](std::uint64_t a_value) {
					for (int i = 0; i < 8; ++i)
						c.push_back(static_cast<std::uint8_t>(a_value >> (i * 8)));
				};
				c.insert(c.end(), { 0x50, 0x51, 0x9C });  // push rax; push rcx; pushfq
				c.insert(c.end(), { 0x48, 0xB9 });        // mov rcx, &g_cave
				imm64(reinterpret_cast<std::uint64_t>(&g_cave));
				c.insert(c.end(), { 0x83, 0x79, 0x04, 0x00 });  // cmp dword [rcx+4], 0
				c.insert(c.end(), { 0x74, 0x00 });              // je global
				const auto je1 = c.size() - 1;
				c.insert(c.end(), { 0x65, 0x8B, 0x04, 0x25, 0x48, 0x00, 0x00, 0x00 });  // mov eax, gs:[0x48]: the thread's id
				c.insert(c.end(), { 0x3B, 0x01 });                                    // cmp eax, [rcx]
				c.insert(c.end(), { 0x74, 0x00 });                                    // je global
				const auto je2 = c.size() - 1;
				c.insert(c.end(), { 0x48, 0x8D, 0x41, static_cast<std::uint8_t>(8 + 4 * a_copy) });  // lea rax, [rcx+copy]
				c.insert(c.end(), { 0xEB, 0x00 });                                                    // jmp load
				const auto jmp = c.size() - 1;
				const auto global = c.size();
				c.insert(c.end(), { 0x48, 0xB8 });  // mov rax, &global
				imm64(reinterpret_cast<std::uint64_t>(a_global));
				const auto load = c.size();
				c.push_back(0x9D);  // popfq
				c.push_back(0xF3);
				if (rex)
					c.push_back(b[1]);
				c.insert(c.end(), { 0x0F, opcode, static_cast<std::uint8_t>(modrm & 0x38) });  // movss or subss xmmN, [rax]
				c.insert(c.end(), { 0x59, 0x58 });                                          // pop rcx; pop rax
				c.insert(c.end(), { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 });                  // jmp [rip]
				imm64(a_site + a_length);
				c[je1] = static_cast<std::uint8_t>(global - (je1 + 1));
				c[je2] = static_cast<std::uint8_t>(global - (je2 + 1));
				c[jmp] = static_cast<std::uint8_t>(load - (jmp + 1));
				return c;
			}

			/**
			* @brief Another plugin's patch in a function whose reads differ in count: a jump from its entry, or a call or jump inside the
			* scanned range, to another module's code. 0 when there is none, which makes the difference a real mismatch.
			*/
			std::uintptr_t ForeignPatch(std::uintptr_t a_start, std::uint32_t a_limit)
			{
				namespace Check = RenderGraph::Engine::CodeCheck;
				if (Check::StartsWithHook(a_start) && !Check::InModule(Check::FollowJumps(a_start), Check::OwnModule()))
					return a_start;
				return Check::ForeignBranchIn(a_start, a_start + a_limit);
			}
		}
	}

	namespace detail
	{
		namespace Tail
		{
			/**
			* @brief Finds every read and checks the counts, then patches. A count that differs where another plugin patched the function
			* leaves the tail unoverlapped (a frame-delta read) or turns async off (a time read of the async step); without such a patch it
			* is fatal. Plugin load, main thread.
			*/
			bool PatchReads(const void* a_delta, const void* a_anim, const void* a_havok, const void* a_step, const void* a_stepSize)
			{
				struct Found
				{
					std::uintptr_t at;
					std::uint32_t length;
					Copy copy;
					const void* global;
				};
				std::vector<Found> found;
				const auto globalOf = [&](Copy a_copy) -> const void* {
					return a_copy == kDeltaCopy ? a_delta : a_copy == kAnimCopy ? a_anim :
					                                    a_copy == kHavokCopy    ? a_havok :
					                                    a_copy == kStepCopy     ? a_step :
					                                                              a_stepSize;
				};
				for (const auto& site : kReadSites) {
					const auto start = REL::RelocationID(site.se, site.ae).address();
					const void* global = globalOf(site.copy);
					std::uint32_t count = 0;
					for (std::uint32_t off = 0; off < site.limit; ++off)
						if (const auto length = ReadsGlobal(start + off, global)) {
							found.push_back({ start + off, length, site.copy, global });
							++count;
							off += length - 1;
						}
					if (count != site.expected) {
						const auto id = REL::Module::IsAE() ? site.ae : site.se;
						if (const auto patch = ForeignPatch(start, site.limit)) {
							logger::warn("[Lane] tail: function {} has {} reads of its frame-delta global, not {}: {} patched it at +{:#x}; the lane step is joined inside the lane pass",
								id, count, site.expected, RenderGraph::Engine::CodeCheck::ModuleName(patch == start ? start : RenderGraph::Engine::CodeCheck::BranchTarget(patch)), patch - start);
							return false;
						}
						RenderGraph::Fatal("simulation lane", fmt::format("function {} at {:#x} has {} reads of its frame-delta global, not {}, and no plugin's hook is in it; this is not the engine's code",
																  id, RenderGraph::Engine::CodeCheck::Offset(start), count, site.expected));
					}
				}
				if (g_async) {
					const auto before = found.size();
					for (const auto& site : kAsyncReadSites) {
						const auto start = REL::RelocationID(site.se, site.ae).address();
						const auto limit = REL::Module::IsAE() ? site.limitAe : site.limitSe;
						const auto expected = REL::Module::IsAE() ? site.expectedAe : site.expectedSe;
						const void* global = globalOf(site.copy);
						std::uint32_t count = 0;
						for (std::uint32_t off = 0; off < limit; ++off)
							if (const auto length = ReadsGlobal(start + off, global)) {
								found.push_back({ start + off, length, site.copy, global });
								++count;
								off += length - 1;
							}
						if (count != expected) {
							const auto id = REL::Module::IsAE() ? site.ae : site.se;
							if (const auto patch = ForeignPatch(start, limit)) {
								logger::warn("[Lane] tail: function {} has {} reads of its time global, not {}: {} patched it at +{:#x}; async acts as queue", id, count, expected,
									RenderGraph::Engine::CodeCheck::ModuleName(patch == start ? start : RenderGraph::Engine::CodeCheck::BranchTarget(patch)), patch - start);
								g_async = false;
								break;
							}
							RenderGraph::Fatal("simulation lane", fmt::format("function {} at {:#x} has {} reads of its time global, not {}, and no plugin's hook is in it; this is not the engine's code",
																	  id, RenderGraph::Engine::CodeCheck::Offset(start), count, expected));
						}
					}
					if (!g_async)
						found.resize(before);
				}
				static SKSE::Trampoline trampoline("CS simulation lane tail");
				trampoline.create(found.size() * 96);
				for (const auto& read : found) {
					// With the Havok input set, the keyframed drive (SE 76268 / AE 78100) runs on the stepping thread with the step's own time.
					// Async steps in the tail, beside main passes that rewrite the global: it reads the lane step's copy there too.
					if (read.copy == kStepCopy && Physics::QueueOn() && !g_async)
						continue;
					const auto code = CaveCode(read.at, read.length, read.copy, read.global);
					auto* cave = static_cast<std::uint8_t*>(trampoline.allocate(code.size()));
					std::memcpy(cave, code.data(), code.size());
					const auto rel = reinterpret_cast<std::intptr_t>(cave) - static_cast<std::intptr_t>(read.at + 5);
					if (rel < INT32_MIN || rel > INT32_MAX) {
						logger::error("[Lane] tail: a cave is out of a jump's reach; the lane is not overlapped");
						return false;
					}
					std::array<std::uint8_t, 9> patch{ 0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90 };
					const auto rel32 = static_cast<std::int32_t>(rel);
					std::memcpy(patch.data() + 1, &rel32, 4);
					REL::safe_write(read.at, patch.data(), read.length);
					++g_cavesPatched;
				}
				return true;
			}
		}
	}
}
