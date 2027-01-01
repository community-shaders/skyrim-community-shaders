#ifndef DCLF_PORTAL_PROGRAMS_HLSLI
#define DCLF_PORTAL_PROGRAMS_HLSLI

// The main camera's portal and occluder programs, and the test Process1 (AE 76553) makes with them before a node's OnVisible.
// It ends in BSCompoundFrustum::Process (AE 76821). PortalViews::Visible is the same test on the CPU, on the same words.

// AMD runs the uniform scan, which visits every record: its RDNA2 compiler makes the short-circuit interpreter below cull visible
// objects.
#if defined(CS_GPU_AMD) && !defined(DCLF_PORTAL_UNIFORM_SCAN)
#	define DCLF_PORTAL_UNIFORM_SCAN 1
#endif

static const uint kPortalSetBytes = 112;                      // Mirrors kPortalSetBytes
static const uint kPortalHeaderBytes = kPortalSetBytes + 16;  // Mirrors kPortalHeaderBytes
static const uint kPortalDirectoryBytes = 32;                 // Mirrors kPortalDirectoryBytes
static const uint kPortalOpBytes = 16;                        // Mirrors kPortalOpBytes
static const uint kPortalNoProgram = 0xFFFFFFFFu;             // Mirrors kPortalNoProgram
// A record's kind (PortalBytecode.h). Accept and reject end the program, the other two test a plane set.
static const uint kPortalOpAccept = 2u;    // Mirrors PortalBytecode::kAccept
static const uint kPortalOpReject = 3u;    // Mirrors PortalBytecode::kReject
static const uint kPortalOpPortal = 7u;    // Mirrors PortalBytecode::kPortal
static const uint kPortalOpOccluder = 8u;  // Mirrors PortalBytecode::kOccluder
// The node flags the test reads (NiAVObject::Flag): kAlwaysDraw, kPreProcessedNode, kNotVisible.
static const uint kPortalNodeAlwaysDraw = 1u << 11;    // Mirrors kPortalNodeAlwaysDraw
static const uint kPortalNodePreprocessed = 1u << 12;  // Mirrors kPortalNodePreprocessed
static const uint kPortalNodeNotVisible = 1u << 20;    // Mirrors kPortalNodeNotVisible
static const uint kPortalReached = 1u << 0;            // Mirrors kPortalReached
static const uint kPortalSkipView = 1u << 1;           // Mirrors kPortalSkipView

// Plane distance in the engine's order, y then x then z, less the constant.
float PortalDistance(float4 a_plane, float3 a_point)
{
	return ((a_plane.y * a_point.y + a_plane.x * a_point.x) + a_point.z * a_plane.z) - a_plane.w;
}

// The sphere test on the view planes (AE 71083). Outside when the bound is wholly behind an active plane.
bool PortalViewTest(ByteAddressBuffer a_programs, float3 a_centre, float a_radius)
{
	const uint mask = a_programs.Load(96u);
	[unroll] for (uint p = 0; p < 6u; ++p)
	{
		if ((mask & (1u << p)) != 0u && PortalDistance(asfloat(a_programs.Load4(p * 16u)), a_centre) <= -a_radius)
			return false;
	}
	return true;
}

// A portal test holds when no active plane has the bound wholly outside, an occluder test when any has part of it outside. The first plane
// that says so decides: a bound leaves most occluders at their first plane.
bool PortalPlaneSetTest(ByteAddressBuffer a_programs, uint a_base, uint a_kind, float3 a_centre, float a_radius)
{
#ifdef DCLF_PORTAL_UNIFORM_SCAN
	// AMD's: one fixed six-plane calculation, without per-plane exits.
	const uint mask = a_programs.Load(a_base + 96u);
	bool outside = false;
	bool notContained = false;
	[unroll] for (uint p = 0; p < 6u; ++p)
	{
		const bool active = (mask & (1u << p)) != 0u;
		const precise float d = PortalDistance(asfloat(a_programs.Load4(a_base + p * 16u)), a_centre);
		outside = outside || (active && d <= -a_radius);
		notContained = notContained || (active && (d <= -a_radius || d < a_radius));
	}
	return a_kind == kPortalOpPortal ? !outside : notContained;
#else
	uint planes = a_programs.Load(a_base + 96u) & 63u;
	const bool outsideDecides = a_kind == kPortalOpPortal;
	[loop] while (planes != 0u)
	{
		const uint p = firstbitlow(planes);
		planes &= planes - 1u;
		const precise float d = PortalDistance(asfloat(a_programs.Load4(a_base + p * 16u)), a_centre);
		if (d <= -a_radius || (!outsideDecides && d < a_radius))
			return !outsideDecides;
	}
	return outsideDecides;
#endif
}

// Records are {kind, set, true target, false target} and only jump forward.
bool PortalProgramRun(ByteAddressBuffer a_programs, uint4 a_entry, uint4 a_entry2, uint a_recordsBase, uint a_setsBase, float3 a_centre, float a_radius)
{
	const uint records = a_recordsBase + a_entry2.x * kPortalOpBytes;
	const uint sets = a_setsBase + a_entry2.y * kPortalSetBytes;
	uint op = a_entry.w;
	// Never reached, but a GPU loop without a bound can take the device down. 4096 is the CPU encoder's own limit.
	const uint available = (max(a_setsBase, a_recordsBase) - a_recordsBase) / kPortalOpBytes;
	const uint operators = min(min(a_entry.y, available - min(a_entry2.x, available)), 4096u);
#ifdef DCLF_PORTAL_UNIFORM_SCAN
	bool accepted = false;
	[loop] for (uint i = 0; i < operators; ++i)
	{
		const uint4 record = a_programs.Load4(records + i * kPortalOpBytes);
		// Accept or reject. One compare: after an `||` of equalities AMD's RDNA2 compiler drops the plane test's own check of the op.
		if ((record.x & ~1u) == kPortalOpAccept) {
			accepted = accepted || (op == i && record.x == kPortalOpAccept);
		} else {
			const bool result = PortalPlaneSetTest(a_programs, sets + record.y * kPortalSetBytes, record.x, a_centre, a_radius);
			op = op == i ? (result ? record.z : record.w) : op;
		}
	}
	return accepted;
#else
	[loop] for (uint step = 0; step < min(a_entry2.w, operators); ++step)
	{
		// A broken program accepts nothing.
		if (op >= operators)
			return false;
		const uint4 record = a_programs.Load4(records + op * kPortalOpBytes);
		// Accept or reject, then neither test. Range compares keep these guards free of equality tests.
		if (record.x - kPortalOpAccept < 2u)
			return record.x == kPortalOpAccept;
		if (record.x - kPortalOpPortal >= 2u || record.y >= a_entry.z)
			return false;
		const bool result = PortalPlaneSetTest(a_programs, sets + record.y * kPortalSetBytes, record.x, a_centre, a_radius);
		op = result ? record.z : record.w;
	}
	return false;
#endif
}

// 1 in view, 0 culled, -1 no program.
int PortalTest(ByteAddressBuffer a_programs, uint a_program, float3 a_centre, float a_radius, bool a_alwaysDraw, bool a_preprocessed, bool a_preprocessHidden)
{
	const uint count = a_programs.Load(kPortalSetBytes);
	// One unsigned test covers kPortalNoProgram too. AMD's RDNA2 compiler gets an || of the two wrong (docs/development/shader-rules.md).
	if (a_program >= count)
		return -1;
	const uint directory = kPortalHeaderBytes + a_program * kPortalDirectoryBytes;
	const uint4 entry = a_programs.Load4(directory);         // flags, operators, sets, first operator
	const uint4 entry2 = a_programs.Load4(directory + 16u);  // first record, first set, cull mode, maximum path length
	if (a_radius == 0.0f && !a_alwaysDraw)
		return 0;
	// A room the walk did not reach is not culled into.
	if (a_program != 0u && (entry.x & kPortalReached) == 0u)
		return 0;
	const uint cullMode = entry2.z;
	if (cullMode == 2u)
		return 0;
	const uint drawMode = a_alwaysDraw ? 1u : cullMode;
	if (drawMode == 1u)
		return 1;
	if (a_preprocessed && cullMode != 4u)
		return a_preprocessHidden ? 0 : 1;
	const bool view = PortalViewTest(a_programs, a_centre, a_radius);
	const uint operators = cullMode == 3u ? 0u : entry.y;
	if (operators == 0u)
		return view ? 1 : 0;
	if ((entry.x & kPortalSkipView) == 0u && !view)
		return 0;
	const uint recordsBase = kPortalHeaderBytes + count * kPortalDirectoryBytes;
	const uint setsBase = recordsBase + a_programs.Load(kPortalSetBytes + 4u) * kPortalOpBytes;
	return PortalProgramRun(a_programs, entry, entry2, recordsBase, setsBase, a_centre, a_radius) ? 1 : 0;
}

// A portal-strict light's gate per object, from the words EncodeStrictGates lays out (StrictGateWords.h).
static const uint kStrictGateClosed = 0xFFFFFFFEu;  // Mirrors kGateClosed
static const uint kStrictGateHeaderBytes = 8;       // Mirrors kGateHeaderWords * 4

// Process1's compound test on a strict light's room program. A point process has no view planes.
bool StrictProgramPass(ByteAddressBuffer a_words, uint a_base, uint a_program, float3 a_centre, float a_radius)
{
	const uint count = a_words.Load(a_base + kPortalSetBytes);
	if (a_program >= count)
		return true;
	const uint directory = a_base + kPortalHeaderBytes + a_program * kPortalDirectoryBytes;
	const uint4 entry = a_words.Load4(directory);
	const uint4 entry2 = a_words.Load4(directory + 16u);
	if (entry.y == 0u)
		return true;
	const uint recordsBase = a_base + kPortalHeaderBytes + count * kPortalDirectoryBytes;
	const uint setsBase = recordsBase + a_words.Load(a_base + kPortalSetBytes + 4u) * kPortalOpBytes;
	return PortalProgramRun(a_words, entry, entry2, recordsBase, setsBase, a_centre, a_radius);
}

// Whether a strict light culls the object.
bool StrictGateRejects(uint a_gatesIndex, uint a_objectGatesIndex, uint a_context, uint a_object, float3 a_centre, float a_radius)
{
	if (min(a_gatesIndex, a_objectGatesIndex) == 0u)
		return false;
	ByteAddressBuffer gates = ResourceDescriptorHeap[a_gatesIndex];
	const uint2 head = gates.Load2(0);  // gates, contexts
	// A context the words do not hold gates nothing.
	if (a_context >= head.y)
		return false;
	StructuredBuffer<uint> column = ResourceDescriptorHeap[a_objectGatesIndex];
	uint objects, stride;
	column.GetDimensions(objects, stride);
	uint gate = a_object < objects ? column[a_object] : 0u;
	gate = gate < head.x ? gate : 0u;
	const uint verdict = gates.Load(kStrictGateHeaderBytes + ((gate + 1u) * head.y + a_context) * 4u);
	if (verdict == kStrictGateClosed)
		return true;
	// kPortalNoProgram is past every program count, which StrictProgramPass lets through.
	const uint base = gates.Load(kStrictGateHeaderBytes + a_context * 4u);
	return !StrictProgramPass(gates, base, verdict, a_centre, a_radius);
}

#endif
