#include "Features/DrawcallLimitFix/Core/Gpu/Pipelines/PipelineCensus.h"

#include <cstring>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

namespace DCLF::PipelineCensus
{
	namespace
	{
		struct Stage
		{
			StageNote note;
			std::uint64_t bytes = 0;
			bool spirv = false;
		};

		struct Pipeline
		{
			std::string name;
			std::uint64_t handle = 0;
			std::uint64_t vertex = 0, pixel = 0;
			std::uint64_t vertexBytes = 0, pixelBytes = 0;
			bool depthEnable = false, depthWrite = false, stencilWrite = false, alphaToCoverage = false;
			std::uint32_t depthFunc = 0, targets = 0;
			FragmentFacts facts;
			std::string findings;
		};

		struct State
		{
			std::mutex mutex;
			ankerl::unordered_dense::map<std::uint64_t, Stage> stages;  // by module hash
			std::vector<Pipeline> pipelines;                            // in creation order
			ankerl::unordered_dense::map<std::uint64_t, std::size_t> byHandle;
			ankerl::unordered_dense::set<std::uint64_t> logged;  // pixel module hash ^ finding, each logged once
			std::uint32_t findings = 0, advisories = 0;
		};

		// Never destroyed, because pipeline builds may still run while the process tears down.
		State& Get()
		{
			static auto* state = new State;
			return *state;
		}

		constexpr std::uint32_t kSpirvMagic = 0x07230203;

		/** @brief a_text as one CSV field: quoted, with its quotes doubled. */
		std::string Field(std::string_view a_text)
		{
			std::string out = "\"";
			for (const char c : a_text) {
				if (c == '"')
					out += '"';
				out += c;
			}
			out += '"';
			return out;
		}

		/** @brief One check's result: a defect is logged, an advisory only listed in pipelines.csv. */
		struct Finding
		{
			std::string_view text;
			bool defect = true;
		};

		/**
		 * @brief The checks of a fragment stage against its pipeline's depth state. Only a SPIR-V stage is checked, and only a
		 * pipeline that tests depth or writes stencil.
		 */
		std::vector<Finding> Check(const Pipeline& a_pipeline)
		{
			std::vector<Finding> found;
			const auto& f = a_pipeline.facts;
			if (!f.known || (!a_pipeline.depthEnable && !a_pipeline.stencilWrite))
				return found;
			const bool writes = a_pipeline.depthWrite || a_pipeline.stencilWrite;
			// The early test changes no result when the pipeline writes no depth or stencil, or when the stage drops no fragment
			// (no discard, no alpha to coverage) and exports no depth: what it writes, the late test would have written.
			const bool earlySafe = a_pipeline.depthEnable && !f.earlyTests && !f.exportsDepth &&
			                       (!writes || (!f.discards && !a_pipeline.alphaToCoverage));
			// Drivers test depth after a stage that may write memory, unless it asks for early tests, so the late test only
			// shades the fragments it then rejects.
			if (earlySafe && f.writesMemory)
				found.push_back({ "late-depth: the stage writes memory without [earlydepthstencil] where early tests are safe, so every occluded fragment is shaded" });
			// A driver may also treat a stage that stores nothing as writing memory. AMD's did for DCLF's bindless stages (their
			// descriptor heap reads), and tested them after shading. Early tests are safe here, so their absence is listed.
			else if (earlySafe)
				found.push_back({ "no-early-tests: early tests are safe and the stage lacks [earlydepthstencil], so a driver that treats it as writing memory tests depth after shading",
					false });
			// Early tests write depth and stencil before the stage runs, so a fragment the stage then drops keeps what they wrote.
			if (f.earlyTests && writes && (f.discards || a_pipeline.alphaToCoverage))
				found.push_back({ "early-depth-write: the stage has [earlydepthstencil] and may drop fragments, and the pipeline writes depth or stencil for them" });
			if (f.earlyTests && f.exportsDepth)
				found.push_back({ "early-depth-export: the stage has [earlydepthstencil] and writes SV_Depth, which the early test ignores" });
			return found;
		}
	}

	FragmentFacts FragmentFactsOf(std::span<const std::byte> a_module)
	{
		FragmentFacts facts;
		const std::size_t words = a_module.size() / 4;
		auto word = [&](std::size_t i) {
			std::uint32_t w;
			std::memcpy(&w, a_module.data() + i * 4, 4);
			return w;
		};
		if (words < 5 || word(0) != kSpirvMagic)
			return facts;
		constexpr std::uint32_t kOpExecutionMode = 16, kOpTypePointer = 32, kOpTypeForwardPointer = 39, kOpFunctionParameter = 55, kOpVariable = 59,
								kOpLoad = 61, kOpStore = 62, kOpCopyMemory = 63, kOpCopyMemorySized = 64, kOpAccessChain = 65, kOpInBoundsAccessChain = 66,
								kOpPtrAccessChain = 67, kOpInBoundsPtrAccessChain = 70, kOpDecorate = 71, kOpMemberDecorate = 72, kOpCopyObject = 83,
								kOpImageWrite = 99, kOpConvertUToPtr = 120, kOpBitcast = 124, kOpSelect = 169, kOpAtomicFirst = 227, kOpAtomicLast = 242,
								kOpPhi = 245, kOpKill = 252, kOpAtomicFlagTestAndSet = 318, kOpAtomicFlagClear = 319, kOpTerminateInvocation = 4416,
								kOpTypeUntypedPointer = 4417, kOpUntypedVariable = 4418, kOpUntypedAccessChain = 4419, kOpUntypedInBoundsAccessChain = 4420,
								kOpUntypedPtrAccessChain = 4423, kOpUntypedInBoundsPtrAccessChain = 4424, kOpDemoteToHelperInvocation = 5380,
								kOpAtomicFMinEXT = 5614, kOpAtomicFMaxEXT = 5615, kOpAtomicFAddEXT = 6035;
		constexpr std::uint32_t kModeEarlyFragmentTests = 9, kDecorationBuiltIn = 11, kBuiltInSampleMask = 20, kBuiltInFragDepth = 22;
		constexpr std::uint32_t kUniform = 2, kImage = 11, kStorageBuffer = 12, kPhysicalStorageBuffer = 5349;
		auto writable = [](std::uint32_t a_class) {
			return a_class == kUniform || a_class == kImage || a_class == kStorageBuffer || a_class == kPhysicalStorageBuffer;
		};
		// Pointer types' storage classes, then each pointer value's, so a store's target is known by its pointer's type.
		ankerl::unordered_dense::map<std::uint32_t, std::uint32_t> typeClass, valueClass;
		auto classOf = [&](std::uint32_t a_value) {
			const auto found = valueClass.find(a_value);
			return found != valueClass.end() ? found->second : 0u;
		};
		for (std::size_t i = 5; i < words;) {
			const std::uint32_t first = word(i);
			const std::uint32_t count = first >> 16, op = first & 0xFFFF;
			if (count == 0 || i + count > words)
				return FragmentFacts{};
			switch (op) {
			case kOpExecutionMode:
				if (count >= 3 && word(i + 2) == kModeEarlyFragmentTests)
					facts.earlyTests = true;
				break;
			case kOpTypePointer:
			case kOpTypeUntypedPointer:
				if (count >= 3)
					typeClass[word(i + 1)] = word(i + 2);
				break;
			case kOpTypeForwardPointer:
				if (count >= 3)
					typeClass[word(i + 1)] = word(i + 2);
				break;
			case kOpUntypedVariable:
				if (count >= 4)
					valueClass[word(i + 2)] = word(i + 3);
				break;
			case kOpFunctionParameter:
			case kOpVariable:
			case kOpLoad:
			case kOpAccessChain:
			case kOpInBoundsAccessChain:
			case kOpPtrAccessChain:
			case kOpInBoundsPtrAccessChain:
			case kOpUntypedAccessChain:
			case kOpUntypedInBoundsAccessChain:
			case kOpUntypedPtrAccessChain:
			case kOpUntypedInBoundsPtrAccessChain:
			case kOpCopyObject:
			case kOpConvertUToPtr:
			case kOpBitcast:
			case kOpSelect:
			case kOpPhi:
				// Result type, then result id.
				if (count >= 3)
					if (const auto found = typeClass.find(word(i + 1)); found != typeClass.end())
						valueClass[word(i + 2)] = found->second;
				break;
			case kOpStore:
			case kOpCopyMemory:
			case kOpCopyMemorySized:
				if (count >= 2 && writable(classOf(word(i + 1))))
					facts.writesMemory = true;
				break;
			case kOpImageWrite:
			case kOpAtomicFlagTestAndSet:
			case kOpAtomicFlagClear:
			case kOpAtomicFMinEXT:
			case kOpAtomicFMaxEXT:
			case kOpAtomicFAddEXT:
				facts.writesMemory = true;
				break;
			case kOpKill:
			case kOpTerminateInvocation:
			case kOpDemoteToHelperInvocation:
				facts.discards = true;
				break;
			case kOpDecorate:
				if (count >= 4 && word(i + 2) == kDecorationBuiltIn) {
					facts.exportsDepth = facts.exportsDepth || word(i + 3) == kBuiltInFragDepth;
					facts.exportsSampleMask = facts.exportsSampleMask || word(i + 3) == kBuiltInSampleMask;
				}
				break;
			case kOpMemberDecorate:
				if (count >= 5 && word(i + 3) == kDecorationBuiltIn) {
					facts.exportsDepth = facts.exportsDepth || word(i + 4) == kBuiltInFragDepth;
					facts.exportsSampleMask = facts.exportsSampleMask || word(i + 4) == kBuiltInSampleMask;
				}
				break;
			default:
				if (op >= kOpAtomicFirst && op <= kOpAtomicLast)
					facts.writesMemory = true;
				break;
			}
			i += count;
		}
		facts.known = true;
		return facts;
	}

	std::uint64_t ModuleHash(std::span<const std::byte> a_module)
	{
		return ankerl::unordered_dense::detail::wyhash::hash(a_module.data(), a_module.size());
	}

	void NoteStage(std::span<const std::byte> a_module, StageNote a_note)
	{
		if (a_module.empty())
			return;
		const std::uint64_t hash = ModuleHash(a_module);
		const bool spirv = a_module.size() >= 4 && [&] {
			std::uint32_t magic;
			std::memcpy(&magic, a_module.data(), 4);
			return magic == kSpirvMagic;
		}();
		auto& state = Get();
		std::lock_guard lock(state.mutex);
		state.stages.insert_or_assign(hash, Stage{ std::move(a_note), a_module.size(), spirv });
	}

	void NotePipeline(const PipelineNote& a_note)
	{
		Pipeline pipeline;
		pipeline.name = a_note.name;
		pipeline.handle = a_note.handle;
		pipeline.vertex = a_note.vertex.empty() ? 0 : ModuleHash(a_note.vertex);
		pipeline.vertexBytes = a_note.vertex.size();
		pipeline.pixel = a_note.pixel.empty() ? 0 : ModuleHash(a_note.pixel);
		pipeline.pixelBytes = a_note.pixel.size();
		pipeline.depthEnable = a_note.depthEnable;
		pipeline.depthWrite = a_note.depthWrite;
		pipeline.stencilWrite = a_note.stencilWrite;
		pipeline.depthFunc = a_note.depthFunc;
		pipeline.alphaToCoverage = a_note.alphaToCoverage;
		pipeline.targets = a_note.targets;
		if (!a_note.pixel.empty())
			pipeline.facts = FragmentFactsOf(a_note.pixel);
		const auto found = Check(pipeline);
		bool defect = false, advisory = false;
		for (const auto& finding : found) {
			pipeline.findings += (pipeline.findings.empty() ? "" : "; ") + std::string(finding.text.substr(0, finding.text.find(':')));
			(finding.defect ? defect : advisory) = true;
		}
		auto& state = Get();
		std::vector<std::string_view> fresh;
		{
			std::lock_guard lock(state.mutex);
			for (const auto& finding : found)
				if (finding.defect && state.logged.insert(pipeline.pixel ^ std::hash<std::string_view>{}(finding.text)).second)
					fresh.push_back(finding.text);
			state.findings += defect ? 1u : 0u;
			state.advisories += advisory ? 1u : 0u;
			if (pipeline.handle)
				state.byHandle.insert_or_assign(pipeline.handle, state.pipelines.size());
			state.pipelines.push_back(std::move(pipeline));
		}
		for (const auto finding : fresh)
			logger::warn("[DCLF] pipeline {}, PS module {:016X}: {}", a_note.name, ModuleHash(a_note.pixel), finding);
	}

	std::string NameOf(std::uint64_t a_handle)
	{
		auto& state = Get();
		std::lock_guard lock(state.mutex);
		const auto found = state.byHandle.find(a_handle);
		return found != state.byHandle.end() ? state.pipelines[found->second].name : std::string{};
	}

	std::string PipelinesCsv()
	{
		auto& state = Get();
		std::lock_guard lock(state.mutex);
		std::string out =
			"name,handle,created,vs_module,vs_bytes,ps_module,ps_bytes,depth_test,depth_write,stencil_write,depth_func,alpha_to_coverage,targets,ps_read,ps_early_tests,"
			"ps_writes_memory,ps_discards,ps_exports_depth,findings\n";
		for (const auto& p : state.pipelines) {
			const auto& f = p.facts;
			out += fmt::format("{},{:016X},{:d},{:016X},{},{:016X},{},{:d},{:d},{:d},{},{:d},{},{:d},{:d},{:d},{:d},{:d},{}\n", Field(p.name), p.handle, p.handle != 0, p.vertex,
				p.vertexBytes, p.pixel, p.pixelBytes, p.depthEnable, p.depthWrite, p.stencilWrite, p.depthFunc, p.alphaToCoverage, p.targets, f.known, f.earlyTests, f.writesMemory,
				f.discards, f.exportsDepth, Field(p.findings));
		}
		return out;
	}

	std::string StagesCsv()
	{
		auto& state = Get();
		std::lock_guard lock(state.mutex);
		std::string out = "module,bytes,format,source,target,defines\n";
		for (const auto& [hash, stage] : state.stages)
			out += fmt::format("{:016X},{},{},{},{},{}\n", hash, stage.bytes, stage.spirv ? "spirv" : "dxil", Field(stage.note.source), Field(stage.note.target),
				Field(stage.note.defines));
		return out;
	}

	std::uint32_t Findings()
	{
		auto& state = Get();
		std::lock_guard lock(state.mutex);
		return state.findings;
	}

	std::uint32_t Advisories()
	{
		auto& state = Get();
		std::lock_guard lock(state.mutex);
		return state.advisories;
	}
}
