#pragma once

// BSCompoundFrustum's token stream and builders, the programs' encoding (PortalPrograms.h) and its CPU evaluation. It needs nothing of
// the engine, because the CPU tests build it.

#include "Features/DrawcallLimitFix/Features/Portals/PortalBytecode.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalPrograms.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalProgramsCpu.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

namespace DCLF::PortalModel
{
	// The token words (4 AND, 5 OR, 6 close, 7 s a portal test, 8 s an occluder test; Finalize appends 1 root, 2 ACCEPT, 3 REJECT).
	inline constexpr std::uint32_t kAnd = 4, kOr = 5, kClose = 6, kPortalTest = 7, kOccluderTest = 8;

	inline bool IsTest(std::uint32_t a_word) { return a_word == kPortalTest || a_word == kOccluderTest; }
	inline bool IsOpen(std::uint32_t a_word) { return a_word == kAnd || a_word == kOr; }

	inline float Dist(const std::array<float, 4>& a_plane, float a_x, float a_y, float a_z)
	{
		return ((a_plane[1] * a_y + a_plane[0] * a_x) + a_plane[2] * a_z) - a_plane[3];
	}

	/** @brief AE 70804: the plane through a, b, c (n = (b - a) x (c - b), normalised; zero below 1e-6). */
	inline std::array<float, 4> PlaneFromPoints(float ax, float ay, float az, float bx, float by, float bz, float cx, float cy, float cz)
	{
		const float e1x = bx - ax, e1y = by - ay, e1z = bz - az;
		const float e2x = cx - bx, e2y = cy - by, e2z = cz - bz;
		float nx = e2z * e1y - e2y * e1z;
		float ny = e2x * e1z - e2z * e1x;
		float nz = e2y * e1x - e2x * e1y;
		const float length = std::sqrt((ny * ny + nx * nx) + nz * nz);
		if (length <= 1e-6f) {
			nx = ny = nz = 0.0f;
		} else {
			const float inverse = 1.0f / length;
			nx *= inverse;
			ny *= inverse;
			nz *= inverse;
		}
		return { nx, ny, nz, (ny * ay + nx * ax) + nz * az };
	}

	/** @brief NiFrustumPlanes' layout: six planes {n, d} (dot(n, p) - d >= 0 inside), active mask, base mask. */
	struct PlaneSet
	{
		std::array<std::array<float, 4>, 6> plane{};
		std::uint32_t mask = 0;
		std::uint32_t base = 0x3F;
		std::uint32_t extra[2]{};
	};
	static_assert(sizeof(PlaneSet) == 0x70 && sizeof(PlaneSet) == kPortalSetBytes);

	/** @brief A BSCompoundFrustum operator record. A test's set index is the next record's word. */
	struct Op
	{
		std::uint32_t word = 0, yes = 0, no = 0;
	};

	/** @brief A compound frustum: the token stream (Finalize makes it a branch program) and its plane sets. */
	struct Program
	{
		std::vector<Op> ops;         // freeOp tokens, then (finalized) root, ACCEPT and REJECT
		std::vector<PlaneSet> sets;  // freePlane in use
		std::uint32_t freeOp = 0, freePlane = 0, firstOp = 0;
		bool skipView = false, finalized = false;
		std::array<float, 3> eye{};  // the camera's position (Reset)
	};

	/** @brief AE 76825: the counts and flags; the arrays' contents stay. */
	inline void Reset(Program& a_program, const std::array<float, 3>& a_eye)
	{
		a_program.eye = a_eye;
		a_program.freePlane = a_program.freeOp = a_program.firstOp = 0;
		a_program.skipView = a_program.finalized = false;
	}

	/** @brief Room for a_count tokens and the three Finalize appends. */
	inline void FitOps(Program& a_program, std::size_t a_count)
	{
		if (a_program.ops.size() < a_count + 4)
			a_program.ops.resize(a_count + 16);
	}

	/** @brief AE 76826 (AND: leaves finalized), AE 76827 (OR), AE 76828 (close): both clear it. */
	inline void Emit(Program& a_program, std::uint32_t a_word)
	{
		FitOps(a_program, a_program.freeOp);
		a_program.ops[a_program.freeOp++].word = a_word;
		if (a_word != kAnd)
			a_program.finalized = false;
	}

	inline void EmitTest(Program& a_program, std::uint32_t a_type, std::uint32_t a_set)
	{
		FitOps(a_program, a_program.freeOp + 1);
		a_program.ops[a_program.freeOp++].word = a_type;
		a_program.ops[a_program.freeOp++].word = a_set;
	}

	inline PlaneSet& Grow(Program& a_program, std::uint32_t a_index)
	{
		if (a_program.sets.size() <= a_index)
			a_program.sets.resize(a_index + 4);
		return a_program.sets[a_index];
	}

	/** @brief AE 76846: the token stream into a branch program, then jump threading. */
	inline void Finalize(Program& a_program)
	{
		auto& p = a_program;
		if (p.finalized || p.freeOp == 0) {
			p.finalized = true;
			return;
		}
		const std::uint32_t n = p.freeOp;
		FitOps(p, n);
		auto& ops = p.ops;
		ops[n].word = 1;
		ops[n + 1].word = 2;
		ops[n + 2].word = 3;
		// Pass 1: each group's closing index. Groups are numbered from 1 in opener order, and group 0 is the top level.
		std::vector<std::uint32_t> closeIndex(n + 2, 0), ids(n + 2, 0);
		std::uint32_t depth = 0, nextId = 1;
		for (std::uint32_t i = 0; i <= n; ++i) {
			const std::uint32_t w = ops[i].word;
			if (w == 1) {
				closeIndex[0] = i;
				if (depth != 0) {
					p.freeOp = 0;  // unbalanced: wiped, not finalized
					return;
				}
			} else if (IsOpen(w)) {
				ids[++depth] = nextId++;
			} else if (w == kClose) {
				if (depth == 0)
					break;
				closeIndex[ids[depth]] = i;
				--depth;
			} else if (IsTest(w)) {
				++i;
			}
		}
		// Pass 2: the branch targets.
		struct Group
		{
			std::uint32_t type = 0, id = 0;
		};
		std::vector<Group> groups(1);
		nextId = 1;
		bool found = false;
		// To the next record or the group's close, by the group's operator. At the top level both ways go to a_top.
		const auto branch = [&](Op& a_op, std::uint32_t a_next, std::uint32_t a_top) {
			const auto [type, id] = groups.back();
			a_op.yes = a_op.no = a_top;
			if (type == kAnd) {
				a_op.yes = a_next;
				a_op.no = closeIndex[id];
			} else if (type == kOr) {
				a_op.yes = closeIndex[id];
				a_op.no = a_next;
			}
		};
		for (std::uint32_t i = 0; i <= n; ++i) {
			auto& op = ops[i];
			const std::uint32_t w = op.word;
			if (w == 1) {
				op.yes = n + 1;
				op.no = n + 2;
			} else if (IsOpen(w)) {
				groups.push_back({ w, nextId++ });
				op.yes = op.no = i + 1;
			} else if (w == kClose) {
				if (groups.size() > 1)
					groups.pop_back();
				branch(op, i + 1, i + 1);
			} else if (IsTest(w)) {
				if (!found) {
					p.firstOp = i;
					found = true;
				}
				branch(op, i + 2, n);
				++i;
			}
		}
		if (!found) {
			p.firstOp = n + 1;
			p.finalized = true;
			return;
		}
		// Pass 3: tests point straight at tests, ACCEPT or REJECT.
		const auto terminal = [&](std::uint32_t a_index) { return a_index >= ops.size() || IsTest(ops[a_index].word) || ops[a_index].word == 2 || ops[a_index].word == 3; };
		for (std::uint32_t i = p.firstOp; i < p.freeOp; ++i) {
			if (!IsTest(ops[i].word))
				continue;
			for (std::uint32_t guard = 0; !terminal(ops[i].yes) && guard < 4096; ++guard)
				ops[i].yes = ops[ops[i].yes].yes;
			for (std::uint32_t guard = 0; !terminal(ops[i].no) && guard < 4096; ++guard)
				ops[i].no = ops[ops[i].no].no;
			++i;
		}
		p.finalized = true;
	}

	/**
	 * @brief AE 76836: drops a single OR group's close, or wraps any other stream in a new unclosed OR.
	 * Like the engine's, the scan does not skip set-index words, so an index of 4, 5 or 6 reads as a token.
	 */
	inline void ReopenAsOr(Program& a_program)
	{
		auto& p = a_program;
		if (p.freeOp > 0 && p.ops[0].word == kOr) {
			std::int32_t depth = 1;
			std::uint32_t i = 1;
			for (; depth > 0 && i < p.freeOp; ++i) {
				if (IsOpen(p.ops[i].word))
					++depth;
				else if (p.ops[i].word == kClose)
					--depth;
			}
			if (i == p.freeOp && depth == 0) {
				--p.freeOp;
				return;
			}
		}
		FitOps(p, p.freeOp);
		for (std::uint32_t i = p.freeOp; i > 0; --i)
			p.ops[i].word = p.ops[i - 1].word;
		++p.freeOp;
		p.ops[0].word = kOr;
	}

	/** @brief AE 76845: one pass taking out adjacent {open, close} pairs. */
	inline void CompactEmptyGroups(Program& a_program)
	{
		auto& p = a_program;
		const std::uint32_t original = p.freeOp;
		if (original == 0)
			return;
		FitOps(p, original);
		const auto word = [&](std::uint32_t a_index) { return a_index < p.ops.size() ? p.ops[a_index].word : 0u; };
		std::uint32_t i = 0, k = 0, current = original;
		do {
			while (current > 0 && IsOpen(word(i + k)) && word(i + k + 1) == kClose) {
				current -= 2;
				k += 2;
				p.freeOp = current;
				if (!(i < current))
					break;
			}
			const std::uint32_t j = i + k;
			if (j < original) {
				p.ops[i].word = word(j);
				if (IsTest(p.ops[i].word)) {
					++i;
					p.ops[i].word = word(j + 1);
				}
			}
			current = p.freeOp;
			++i;
		} while (i < current);
	}

	/** @brief AE 76834: the source's tokens and sets appended, its set indices rebased. */
	inline void Merge(Program& a_destination, const Program& a_source)
	{
		auto& d = a_destination;
		d.finalized = false;
		FitOps(d, d.freeOp + a_source.freeOp);
		if (d.sets.size() < d.freePlane + a_source.freePlane + 1)
			d.sets.resize(d.freePlane + a_source.freePlane + 4);
		for (std::uint32_t i = 0; i < a_source.freeOp; ++i)
			d.ops[d.freeOp + i].word = a_source.ops[i].word;
		for (std::uint32_t j = 0; j < a_source.freePlane; ++j)
			d.sets[d.freePlane + j] = a_source.sets[j];
		for (std::uint32_t i = d.freeOp; i < d.freeOp + a_source.freeOp; ++i)
			if (IsTest(d.ops[i].word))
				d.ops[++i].word += d.freePlane;
		d.freeOp += a_source.freeOp;
		d.freePlane += a_source.freePlane;
	}

	/** @brief AE 76838: the parent's stream for a child room, with each set a_turnOff names turned off. */
	template <class TurnOff>
	void CopyMasked(Program& a_out, const Program& a_parent, TurnOff&& a_turnOff)
	{
		auto& t = a_out;
		Reset(t, t.eye);
		const std::uint32_t n = a_parent.freeOp;
		FitOps(t, n);
		if (t.sets.size() < a_parent.freePlane + 1)
			t.sets.resize(a_parent.freePlane + 4);
		for (std::uint32_t i = 0; i < n; ++i) {
			const std::uint32_t w = a_parent.ops[i].word;
			t.ops[i].word = w;
			if (IsTest(w) && i + 1 < n) {
				const std::uint32_t s = a_parent.ops[i + 1].word;
				const PlaneSet& set = s < a_parent.sets.size() ? a_parent.sets[s] : PlaneSet{};
				// In a builder's stream the tests' sets ascend, so the kept index is also the running count.
				t.ops[i + 1].word = t.freePlane;
				Grow(t, std::max(s, t.freePlane));
				t.sets[s] = set;
				++t.freePlane;
				if (a_turnOff(set))
					t.sets[s].mask = 0;
				++i;
			}
		}
		t.freeOp = n;
		CompactEmptyGroups(t);
	}

	/** @brief One side of a portal. A room side's program is null when the walk did not reach it. An unbound side always has unbound space's. */
	struct SharedSide
	{
		const Program* program = nullptr;
		bool unbound = false;
		bool visibleUnbound = false;
	};

	/**
	 * @brief BuildSharedCompoundFrustum (AE 106379): the OR of the portal's two rooms' programs, each taken when its room is reached and has
	 * operators. When a side is in view with no operators, the frustum is left empty and unfinalized: the view test alone. An unbound
	 * side adds no operators: the engine takes it only when its program has none.
	 */
	inline void SharedFrustum(Program& a_out, const SharedSide& a_entrance, const SharedSide& a_exit, const std::array<float, 3>& a_eye)
	{
		const auto in = [](const SharedSide& a_side) { return a_side.unbound ? a_side.visibleUnbound : a_side.program != nullptr; };
		const auto use = [&](const SharedSide& a_side) {
			if (!a_side.program)
				return false;
			return a_side.unbound == (a_side.program->freeOp == 0);
		};
		const bool useEntrance = use(a_entrance), useExit = use(a_exit);
		Reset(a_out, a_eye);
		const auto open = [&](const SharedSide& a_side) { return in(a_side) && a_side.program && a_side.program->freeOp == 0; };
		if (open(a_entrance) || open(a_exit))
			return;
		if (useEntrance && useExit) {
			Emit(a_out, kOr);
			Merge(a_out, *a_entrance.program);
			Merge(a_out, *a_exit.program);
			Emit(a_out, kClose);
		} else if (useEntrance) {
			Merge(a_out, *a_entrance.program);
		} else if (useExit) {
			Merge(a_out, *a_exit.program);
		}
		CompactEmptyGroups(a_out);
		Finalize(a_out);
	}

	/** @brief One directory entry's source. */
	struct EncodeEntry
	{
		const Program* program = nullptr;
		std::uint32_t cullMode = 0;
		bool room = false;  // a room's program (1 + index); unbound space's (program 0) drops skipViewFrustum
	};

	struct EncodeError
	{
		std::uint32_t program = 0;
		const char* what = nullptr;
	};

	/** @brief Writes PortalPrograms.h's words. A stream the lowering rejects is reported to a_onError and encoded as a single ACCEPT. */
	template <class OnError>
	void Encode(const PlaneSet& a_view, std::span<const EncodeEntry> a_entries, std::vector<std::uint32_t>& a_words, OnError&& a_onError)
	{
		a_words.clear();
		const auto* view = reinterpret_cast<const std::uint32_t*>(&a_view);
		a_words.insert(a_words.end(), view, view + kPortalSetBytes / 4);
		const std::size_t header = a_words.size();
		const auto count = static_cast<std::uint32_t>(a_entries.size());
		a_words.insert(a_words.end(), { count, 0u, 0u, 0u });
		const std::size_t directory = a_words.size();
		a_words.resize(directory + std::size_t(count) * (kPortalDirectoryBytes / 4), 0u);
		std::uint32_t records = 0, sets = 0;
		std::vector<PortalBytecode::Compiled> compiled(count);
		std::vector<std::uint32_t> setWords;
		for (std::uint32_t p = 0; p < count; ++p) {
			const auto& source = a_entries[p];
			const Program* program = source.program;
			auto* entry = a_words.data() + directory + std::size_t(p) * (kPortalDirectoryBytes / 4);
			entry[6] = source.cullMode;
			if (!program)
				continue;
			entry[0] = kPortalReached | (source.room && program->skipView ? kPortalSkipView : 0u);
			const std::uint32_t ops = program->freeOp && program->finalized ? std::min<std::uint32_t>(program->freeOp + 3, static_cast<std::uint32_t>(program->ops.size())) : 0u;
			const std::uint32_t planes = ops ? std::min<std::uint32_t>(program->freePlane, static_cast<std::uint32_t>(program->sets.size())) : 0u;
			// It accepts the bound, and the view test still applies.
			if (ops) {
				try {
					compiled[p] = PortalBytecode::Lower<Op>(std::span(program->ops).first(ops), program->firstOp, planes);
				} catch (const std::exception& e) {
					compiled[p] = PortalBytecode::AcceptAll();
					a_onError(EncodeError{ p, e.what() });
				}
			}
			entry[1] = static_cast<std::uint32_t>(compiled[p].instructions.size());
			entry[2] = planes;  // entry[3], the first record, is 0
			entry[4] = records;
			entry[5] = sets;
			entry[7] = compiled[p].maxSteps;
			records += entry[1];
			sets += planes;
			const auto* words = reinterpret_cast<const std::uint32_t*>(program->sets.data());
			setWords.insert(setWords.end(), words, words + std::size_t(planes) * (kPortalSetBytes / 4));
		}
		a_words[header + 1] = records;
		a_words[header + 2] = sets;
		for (const auto& program : compiled)
			for (const auto& op : program.instructions)
				a_words.insert(a_words.end(), { op.kind, op.set, op.yes, op.no });
		a_words.insert(a_words.end(), setWords.begin(), setWords.end());
	}

	enum class Reason : std::uint8_t
	{
		kNoProgram,
		kZeroRadius,
		kNotReached,  // detail: the room (program - 1)
		kCullMode2,
		kAlways,
		kPreprocessed,
		kViewPlane,  // detail: the plane
		kView,
		kAccepted,  // detail: the record
		kRejected,  // detail: the record
	};
	struct Verdict
	{
		int visible = -1;  // 1 in view, 0 culled, -1 no program
		Reason reason = Reason::kNoProgram;
		std::uint32_t detail = 0;
	};

	/**
	 * @brief PortalPrograms.hlsli's PortalTest on the CPU. a_nodeFlags holds the Portals::kPortalNode bits.
	 * Throws on an encoding the producer's invariants exclude, where the GPU rejects the bound.
	 */
	inline Verdict Visible(std::span<const std::uint32_t> a_words, std::uint32_t a_program, const float a_centre[3], float a_radius, std::uint32_t a_nodeFlags)
	{
		constexpr std::size_t kHeader = kPortalSetBytes / 4, kDirectory = kPortalHeaderBytes / 4, kEntry = kPortalDirectoryBytes / 4, kOp = kPortalOpBytes / 4,
							  kSet = kPortalSetBytes / 4;
		const auto word = [&](std::size_t a_index) { return a_index < a_words.size() ? a_words[a_index] : 0u; };
		const auto plane = [&](std::size_t a_index) {
			std::array<float, 4> p;
			for (std::size_t c = 0; c < 4; ++c)
				p[c] = std::bit_cast<float>(word(a_index + c));
			return p;
		};
		const std::uint32_t count = word(kHeader);
		if (a_program == kPortalNoProgram || a_program >= count)
			return { -1, Reason::kNoProgram };
		const std::size_t entry = kDirectory + std::size_t(a_program) * kEntry;
		const std::uint32_t flags = word(entry), ops = word(entry + 1), sets = word(entry + 2), firstOp = word(entry + 3);
		const std::uint32_t firstRecord = word(entry + 4), firstSet = word(entry + 5), cullMode = word(entry + 6);
		const bool alwaysDraw = a_nodeFlags & Portals::kPortalNodeAlwaysDraw, preprocessed = a_nodeFlags & Portals::kPortalNodePreprocessed, hidden = a_nodeFlags & Portals::kPortalNodeNotVisible;
		if (a_radius == 0.0f && !alwaysDraw)
			return { 0, Reason::kZeroRadius };
		if (a_program != 0 && !(flags & kPortalReached))
			return { 0, Reason::kNotReached, a_program - 1 };
		if (cullMode == 2)
			return { 0, Reason::kCullMode2 };
		if (cullMode == 1 || alwaysDraw)
			return { 1, Reason::kAlways };
		if (preprocessed && cullMode != 4)
			return { hidden ? 0 : 1, Reason::kPreprocessed };
		const auto distance = [&](const std::array<float, 4>& p) { return Dist(p, a_centre[0], a_centre[1], a_centre[2]); };
		Verdict viewVerdict{ 1, Reason::kView };
		const std::uint32_t viewMask = word(24);
		for (std::uint32_t p = 0; p < 6; ++p)
			if (((viewMask >> p) & 1) && distance(plane(std::size_t(p) * 4)) <= -a_radius) {
				viewVerdict = { 0, Reason::kViewPlane, p };
				break;
			}
		if (cullMode == 3 || ops == 0 || (!(flags & kPortalSkipView) && !viewVerdict.visible))
			return viewVerdict;
		const std::size_t recordsBase = kDirectory + std::size_t(count) * kEntry, records = recordsBase + std::size_t(firstRecord) * kOp;
		const std::size_t setsBase = recordsBase + std::size_t(word(kHeader + 1)) * kOp + std::size_t(firstSet) * kSet;
		std::uint32_t op = firstOp;
		for (std::uint32_t step = 0; step < word(entry + 7); ++step) {
			if (op >= ops)
				throw std::logic_error("portal bytecode: invalid instruction");
			const std::size_t record = records + std::size_t(op) * kOp;
			const std::uint32_t type = word(record);
			if (type == 2)
				return { 1, Reason::kAccepted, op };
			if (type == 3)
				return { 0, Reason::kRejected, op };
			bool result = false;
			if (type == 7 || type == 8) {
				const std::uint32_t set = word(record + 1);
				if (set >= sets)
					throw std::logic_error("portal bytecode: invalid plane set");
				const std::size_t base = setsBase + std::size_t(set) * kSet;
				const std::uint32_t mask = word(base + 24);
				if (!mask) {
					result = type == 7;
				} else {
					std::uint32_t p = 0;
					for (; p < 6; ++p) {
						if (!((mask >> p) & 1))
							continue;
						const float d = distance(plane(base + std::size_t(p) * 4));
						if (d <= -a_radius || (type == 8 && d < a_radius))
							break;
					}
					result = type == 7 ? p == 6 : p != 6;
				}
			}
			op = word(record + (result ? 2 : 3));
		}
		throw std::logic_error("portal bytecode: validated path did not terminate");
	}
}
