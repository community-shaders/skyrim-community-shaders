#include "ShaderCheck.h"

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>

#if defined(_MSC_VER)
#	pragma warning(push, 0)
#endif
#include "source/opcode.h"
#include "source/opt/build_module.h"
#include "source/opt/ir_context.h"
#if defined(_MSC_VER)
#	pragma warning(pop)
#endif

namespace ShaderCheck
{
	namespace
	{
		using spv::Op;
		using spvtools::opt::BasicBlock;
		using spvtools::opt::Function;
		using spvtools::opt::Instruction;
		using spvtools::opt::IRContext;

		std::string_view StageName(spv::ExecutionModel a_model)
		{
			switch (a_model) {
			case spv::ExecutionModel::Vertex:
				return "vertex";
			case spv::ExecutionModel::TessellationControl:
				return "hull";
			case spv::ExecutionModel::TessellationEvaluation:
				return "domain";
			case spv::ExecutionModel::Geometry:
				return "geometry";
			case spv::ExecutionModel::Fragment:
				return "pixel";
			case spv::ExecutionModel::GLCompute:
				return "compute";
			default:
				return "other";
			}
		}

		bool IsAtomic(Op a_op) { return spvOpcodeIsAtomicOp(a_op); }

		/** @brief One entry function of the module. */
		class FunctionCheck
		{
		public:
			FunctionCheck(IRContext& a_context, Function& a_function, spv::ExecutionModel a_model, std::string a_entryPoint, std::vector<Finding>& a_findings) :
				context(a_context), function(a_function), model(a_model), entryPoint(std::move(a_entryPoint)), findings(a_findings),
				defs(*a_context.get_def_use_mgr()), cfg(*a_context.cfg()), dominators(*a_context.GetDominatorAnalysis(&a_function))
			{
				for (BasicBlock& block : function)
					if (dominators.Dominates(function.entry().get(), &block))
						blocks.push_back(&block);
			}

			void Run()
			{
				if (model == spv::ExecutionModel::Fragment)
					CheckStores();
				// Most functions merge no constant into a branch: number the values only when one does.
				bool candidate = false;
				for (BasicBlock* block : blocks)
					candidate |= block->terminator()->opcode() == Op::OpBranchConditional && CouldGuard(*block);
				if (!candidate)
					return;
				NumberValues();
				for (BasicBlock* block : blocks)
					if (block->terminator()->opcode() == Op::OpBranchConditional)
						CheckMerge(*block);
			}

		private:
			// Constants and conditions

			std::optional<std::uint64_t> Constant(std::uint32_t a_id) const
			{
				const Instruction* def = defs.GetDef(a_id);
				switch (def->opcode()) {
				case Op::OpConstantTrue:
					return 1;
				case Op::OpConstantFalse:
				case Op::OpConstantNull:
					return 0;
				case Op::OpConstant:
					{
						const auto& words = def->GetInOperand(0).words;
						return words.size() > 1 ? (std::uint64_t(words[1]) << 32 | words[0]) : words[0];
					}
				default:
					return std::nullopt;
				}
			}

			/** @brief What a_id is when the block is entered from a_from, if that is a constant. */
			std::optional<std::uint64_t> ValueFrom(std::uint32_t a_id, const BasicBlock& a_block, std::uint32_t a_from, int a_depth = 0) const
			{
				if (const auto constant = Constant(a_id))
					return constant;
				if (a_depth > 4)
					return std::nullopt;
				const Instruction* def = defs.GetDef(a_id);
				switch (def->opcode()) {
				case Op::OpPhi:
					{
						const BasicBlock* home = context.get_instr_block(const_cast<Instruction*>(def));
						std::optional<std::uint64_t> all;
						for (std::uint32_t i = 0; i + 1 < def->NumInOperands(); i += 2) {
							// A phi of the block itself takes the edge's value. One of an earlier block must have the same value on all of its edges.
							if (home == &a_block && def->GetSingleWordInOperand(i + 1) != a_from)
								continue;
							const auto value = Constant(def->GetSingleWordInOperand(i));
							if (home == &a_block)
								return value ? value : ValueFrom(def->GetSingleWordInOperand(i), a_block, a_from, a_depth + 1);
							if (!value || (all && *all != *value))
								return std::nullopt;
							all = value;
						}
						return all;
					}
				case Op::OpLogicalNot:
					{
						const auto value = ValueFrom(def->GetSingleWordInOperand(0), a_block, a_from, a_depth + 1);
						return value ? std::optional<std::uint64_t>(!*value) : std::nullopt;
					}
				case Op::OpIEqual:
				case Op::OpINotEqual:
				case Op::OpLogicalEqual:
				case Op::OpLogicalNotEqual:
					{
						const auto left = ValueFrom(def->GetSingleWordInOperand(0), a_block, a_from, a_depth + 1);
						const auto right = ValueFrom(def->GetSingleWordInOperand(1), a_block, a_from, a_depth + 1);
						if (!left || !right)
							return std::nullopt;
						const bool equal = def->opcode() == Op::OpIEqual || def->opcode() == Op::OpLogicalEqual;
						return std::uint64_t((*left == *right) == equal);
					}
				default:
					return std::nullopt;
				}
			}

			bool CouldGuard(const BasicBlock& a_block) const
			{
				return cfg.preds(a_block.id()).size() >= 2 && a_block.begin()->opcode() == Op::OpPhi;
			}

			// Value numbers: equal numbers mean the driver can see the two are the same value.

			void NumberValues()
			{
				// A root that the stage writes gives no value twice.
				std::unordered_set<std::uint32_t> written;
				for (BasicBlock* block : blocks)
					for (const Instruction& inst : *block)
						if (inst.opcode() == Op::OpStore || inst.opcode() == Op::OpCopyMemory || IsAtomic(inst.opcode()))
							written.insert(Root(inst.GetSingleWordInOperand(0)));

				std::map<std::vector<std::uint32_t>, std::uint32_t> table;
				// Blocks are stored with a dominator before what it dominates, so operands are numbered first. Only a phi can name a later
				// value, and a phi keeps its own number.
				for (BasicBlock* block : blocks)
					for (const Instruction& inst : *block) {
						if (inst.result_id() == 0)
							continue;
						const Op op = inst.opcode();
						if (op == Op::OpCopyObject) {
							numbers[inst.result_id()] = Number(inst.GetSingleWordInOperand(0));
							continue;
						}
						const bool load = op == Op::OpLoad && inst.NumInOperands() == 1 && !written.contains(Root(inst.GetSingleWordInOperand(0)));
						if (!load && !context.IsCombinatorInstruction(&inst))
							continue;
						if (op == Op::OpPhi || op == Op::OpLoad && !load)
							continue;
						std::vector<std::uint32_t> key{ std::uint32_t(op), inst.type_id() };
						for (std::uint32_t i = 0; i < inst.NumInOperands(); ++i) {
							const auto& operand = inst.GetInOperand(i);
							if (spvIsIdType(operand.type))
								key.push_back(Number(operand.words[0]));
							else
								key.insert(key.end(), operand.words.begin(), operand.words.end());
						}
						if (spvOpcodeIsCommutativeBinaryOperator(op) && key.size() == 4 && key[3] < key[2])
							std::swap(key[2], key[3]);
						numbers[inst.result_id()] = table.try_emplace(std::move(key), inst.result_id()).first->second;
					}
			}

			std::uint32_t Number(std::uint32_t a_id) const
			{
				const auto found = numbers.find(a_id);
				return found == numbers.end() ? a_id : found->second;
			}

			/** @brief The variable a pointer or a loaded descriptor comes from. */
			std::uint32_t Root(std::uint32_t a_id) const
			{
				for (;;) {
					const Instruction* def = defs.GetDef(a_id);
					switch (def->opcode()) {
					case Op::OpAccessChain:
					case Op::OpInBoundsAccessChain:
					case Op::OpPtrAccessChain:
					case Op::OpCopyObject:
					case Op::OpImageTexelPointer:
					case Op::OpLoad:
						a_id = def->GetSingleWordInOperand(0);
						continue;
					default:
						return a_id;
					}
				}
			}

			// Equality guards

			/** @brief A value the compiler takes for a constant where a condition is assumed to be a_value. */
			struct Assumed
			{
				std::uint32_t number;
				const Instruction* test;
				bool whole;  // the condition itself, not a value it compares with a constant
			};

			/** @brief What follows from a condition being false: the condition's own value, and what it says equals a constant. */
			void AssumeFalse(std::uint32_t a_condition, std::vector<Assumed>& a_out) const
			{
				const Instruction* def = defs.GetDef(a_condition);
				if (def->opcode() == Op::OpUndef || Constant(a_condition))
					return;
				a_out.push_back({ Number(a_condition), def, true });
				switch (def->opcode()) {
				case Op::OpLogicalOr:
					AssumeFalse(def->GetSingleWordInOperand(0), a_out);
					AssumeFalse(def->GetSingleWordInOperand(1), a_out);
					break;
				case Op::OpINotEqual:
				case Op::OpLogicalNotEqual:
					for (std::uint32_t side = 0; side < 2; ++side) {
						const std::uint32_t value = def->GetSingleWordInOperand(side);
						if (Constant(def->GetSingleWordInOperand(1 - side)) && !Constant(value))
							a_out.push_back({ Number(value), def, false });
					}
					break;
				default:
					break;
				}
			}

			struct Use
			{
				const Instruction* inst = nullptr;
				const Assumed* assumed = nullptr;
			};

			/** @brief The first use of an assumed value in the code that a_first dominates. */
			Use FindUse(const BasicBlock& a_first, const std::vector<Assumed>& a_assumed) const
			{
				const auto match = [&](std::uint32_t a_id) -> const Assumed* {
					const std::uint32_t number = Number(a_id);
					const auto found = std::ranges::find(a_assumed, number, &Assumed::number);
					return found == a_assumed.end() ? nullptr : &*found;
				};
				for (const BasicBlock* block : blocks) {
					const bool inside = dominators.Dominates(&a_first, block);
					for (const Instruction& inst : *block) {
						if (inst.opcode() == Op::OpPhi) {
							// A phi reads its value at the end of the block it comes from.
							for (std::uint32_t i = 0; i + 1 < inst.NumInOperands(); i += 2)
								if (const auto* assumed = match(inst.GetSingleWordInOperand(i)))
									if (const BasicBlock* from = cfg.block(inst.GetSingleWordInOperand(i + 1)); dominators.Dominates(&a_first, from))
										return { &inst, assumed };
							continue;
						}
						if (!inside)
							continue;
						const Assumed* assumed = nullptr;
						inst.ForEachInId([&](const std::uint32_t* a_id) {
							if (!assumed)
								assumed = match(*a_id);
						});
						if (assumed)
							return { &inst, assumed };
					}
				}
				return {};
			}

			/** @brief The block a_block, if every way into it is from a_from. Only then does what a_from decided hold in it. */
			const BasicBlock* OnlyFrom(std::uint32_t a_block, const BasicBlock& a_from) const
			{
				const auto& preds = cfg.preds(a_block);
				return std::ranges::all_of(preds, [&](std::uint32_t a_pred) { return a_pred == a_from.id(); }) ? cfg.block(a_block) : nullptr;
			}

			/**
			 * @brief A merge whose branch is decided by which side of the dominating branch ran (see ShaderCheck.h).
			 *
			 * The driver fails where the dominating branch's false side always gives true: it then takes that branch's condition as false in
			 * the merge's false successor.
			 */
			void CheckMerge(BasicBlock& a_merge)
			{
				const Instruction* branch = a_merge.terminator();
				const std::uint32_t condition = branch->GetSingleWordInOperand(0);
				const std::uint32_t successors[2] = { branch->GetSingleWordInOperand(2), branch->GetSingleWordInOperand(1) };
				if (successors[0] == successors[1] || cfg.preds(a_merge.id()).size() < 2)
					return;
				BasicBlock* head = dominators.ImmediateDominator(&a_merge);
				if (!head || head->terminator()->opcode() != Op::OpBranchConditional)
					return;
				const std::uint32_t sides[2] = { head->terminator()->GetSingleWordInOperand(2), head->terminator()->GetSingleWordInOperand(1) };
				if (sides[0] == sides[1])
					return;
				// What the merge's condition is when the head's false side ran.
				bool any = false;
				for (const std::uint32_t pred : cfg.preds(a_merge.id())) {
					const BasicBlock* from = cfg.block(pred);
					const bool direct = from == head && sides[0] == a_merge.id();
					const bool through = from != head && sides[0] != a_merge.id() && OnlyFrom(sides[0], *head) && dominators.Dominates(sides[0], pred);
					if (!direct && !through)
						continue;
					if (!ValueFrom(condition, a_merge, pred).value_or(0))
						return;
					any = true;
				}
				// The merge's false successor: the head's false side never gets there.
				const BasicBlock* after = any ? OnlyFrom(successors[0], a_merge) : nullptr;
				if (!after)
					return;
				const std::uint32_t test = head->terminator()->GetSingleWordInOperand(0);
				// An explicit OpLogicalNot, at the head or the merge, gave correct code.
				if (defs.GetDef(test)->opcode() == Op::OpLogicalNot || defs.GetDef(condition)->opcode() == Op::OpLogicalNot)
					return;
				std::vector<Assumed> assumed;
				AssumeFalse(test, assumed);
				if (const Use use = FindUse(*after, assumed); use.inst)
					ReportGuard(*branch, use);
			}

			std::string ConstantText(const Instruction& a_test) const
			{
				for (std::uint32_t side = 0; side < 2 && side < a_test.NumInOperands(); ++side)
					if (const auto value = Constant(a_test.GetSingleWordInOperand(side))) {
						if (*value == 0xFFFFFFFFull)
							return "0xFFFFFFFF";
						return std::to_string(*value);
					}
				return "the constant";
			}

			void ReportGuard(const Instruction& a_branch, const Use& a_use)
			{
				Finding finding{ Hazard::EqualityGuard, Level::Error, entryPoint, std::string(StageName(model)) };
				if (!Locate(*a_use.assumed->test, finding.file, finding.line))
					Locate(a_branch, finding.file, finding.line);
				Locate(*a_use.inst, finding.useFile, finding.useLine);
				finding.message = a_use.assumed->whole ? std::string(
															 "the first test of an `||` is used again past the exit or branch it guards. This is risky for AMD's RDNA2 "
															 "compiler, which can take the wrong result for it there") :
				                                         "a value tested for equality with " + ConstantText(*a_use.assumed->test) +
				                                             " first in an `||` is used past the exit or branch it guards. This is risky for AMD's RDNA2 compiler, "
				                                             "which can take it for that constant there";
				finding.message += ". Use one unsigned compare, or a select in place of the guard (docs/development/shader-rules.md, Early exits)";
				Add(std::move(finding));
			}

			// Stores through per-lane descriptors

			bool NonUniform(std::uint32_t a_id) const
			{
				return !context.get_decoration_mgr()->WhileEachDecoration(a_id, std::uint32_t(spv::Decoration::NonUniform), [](const Instruction&) { return false; });
			}

			/** @brief Whether the descriptor behind a pointer or an image is picked by an index marked NonUniform. */
			bool PerLaneDescriptor(std::uint32_t a_id) const
			{
				for (;;) {
					const Instruction* def = defs.GetDef(a_id);
					switch (def->opcode()) {
					case Op::OpAccessChain:
					case Op::OpInBoundsAccessChain:
						{
							const std::uint32_t base = def->GetSingleWordInOperand(0);
							if (defs.GetDef(base)->opcode() == Op::OpVariable && def->NumInOperands() > 1 && ArrayOfResources(base)) {
								// The first index picks the descriptor. DXC marks the chain when any index is marked, also one that is an offset in
								// the resource, so the chain's own mark counts only where no such offset explains it.
								const std::uint32_t descriptor = def->GetSingleWordInOperand(1);
								if (NonUniform(descriptor))
									return true;
								if (Constant(descriptor) || !NonUniform(a_id))
									return false;
								for (std::uint32_t i = 2; i < def->NumInOperands(); ++i)
									if (NonUniform(def->GetSingleWordInOperand(i)))
										return false;
								return true;
							}
							a_id = base;
							break;
						}
					case Op::OpCopyObject:
					case Op::OpImageTexelPointer:
					case Op::OpLoad:
						a_id = def->GetSingleWordInOperand(0);
						break;
					default:
						return false;
					}
				}
			}

			bool ArrayOfResources(std::uint32_t a_variable) const
			{
				const Instruction* pointer = defs.GetDef(defs.GetDef(a_variable)->type_id());
				const Op pointee = defs.GetDef(pointer->GetSingleWordInOperand(1))->opcode();
				return pointee == Op::OpTypeRuntimeArray || pointee == Op::OpTypeArray;
			}

			void CheckStores()
			{
				bool early = false;
				for (const Instruction& mode : context.module()->execution_modes())
					early |= mode.GetSingleWordInOperand(0) == function.result_id() && spv::ExecutionMode(mode.GetSingleWordInOperand(1)) == spv::ExecutionMode::EarlyFragmentTests;
				for (const BasicBlock* block : blocks)
					for (const Instruction& inst : *block) {
						const Op op = inst.opcode();
						// OpAtomicLoad writes nothing.
						const bool writes = op == Op::OpStore || op == Op::OpImageWrite || op == Op::OpCopyMemory || (IsAtomic(op) && op != Op::OpAtomicLoad);
						if (!writes || !PerLaneDescriptor(inst.GetSingleWordInOperand(0)))
							continue;
						Finding finding{ Hazard::NonUniformStore, early ? Level::Error : Level::Warning, entryPoint, std::string(StageName(model)) };
						Locate(inst, finding.file, finding.line);
						finding.message = std::string(IsAtomic(op) ? "an atomic" : "a store") +
						                  " in a pixel stage goes through a descriptor marked NonUniform. This is risky for AMD's GCN compiler (Vega and older), which loops over the lanes' descriptors, "
						                  "endlessly when the first lane is a helper lane" +
						                  (early ? ", which this stage's early depth tests make common" : "") +
						                  ". Use a uniform index, such as DeviceStoreUniform (docs/development/shader-rules.md, Store through a shared descriptor)";
						Add(std::move(finding));
					}
			}

			// Output

			/** @brief Sets where a_inst is in the source. False without debug info. */
			bool Locate(const Instruction& a_inst, std::string& a_file, std::uint32_t& a_line) const
			{
				const Instruction* line = nullptr;
				for (const Instruction& entry : a_inst.dbg_line_insts())
					if (entry.opcode() == Op::OpLine)
						line = &entry;
				if (!line)
					return false;
				a_file = defs.GetDef(line->GetSingleWordInOperand(0))->GetInOperand(0).AsString();
				a_line = line->GetSingleWordInOperand(1);
				return true;
			}

			void Add(Finding a_finding)
			{
				// An inlined helper gives the same finding once per call.
				const bool repeated = a_finding.line != 0 && std::ranges::any_of(findings, [&](const Finding& a_other) {
					return a_other.hazard == a_finding.hazard && a_other.level == a_finding.level && a_other.file == a_finding.file && a_other.line == a_finding.line &&
					       a_other.entryPoint == a_finding.entryPoint;
				});
				if (!repeated)
					findings.push_back(std::move(a_finding));
			}

			IRContext& context;
			Function& function;
			spv::ExecutionModel model;
			std::string entryPoint;
			std::vector<Finding>& findings;
			spvtools::opt::analysis::DefUseManager& defs;
			spvtools::opt::CFG& cfg;
			spvtools::opt::DominatorAnalysis& dominators;
			std::vector<BasicBlock*> blocks;  // the reachable ones, a dominator before what it dominates
			std::unordered_map<std::uint32_t, std::uint32_t> numbers;
		};
	}

	std::vector<Finding> Check(std::span<const std::uint32_t> a_spirv, std::string& a_error)
	{
		a_error.clear();
		std::vector<Finding> findings;
		std::string messages;
		const auto context = spvtools::BuildModule(SPV_ENV_VULKAN_1_3, [&](spv_message_level_t a_level, const char*, const spv_position_t&, const char* a_message) {
			if (a_level <= SPV_MSG_ERROR && a_message)
				messages += (messages.empty() ? "" : "; ") + std::string(a_message); }, a_spirv.data(), a_spirv.size());
		if (!context) {
			a_error = messages.empty() ? "not a SPIR-V module" : messages;
			return findings;
		}
		// DXC inlines every call itself, except in builds without optimization.
		bool calls = false;
		for (Function& function : *context->module())
			function.ForEachInst([&](const Instruction* a_inst) { calls |= a_inst->opcode() == Op::OpFunctionCall; });
		if (calls) {
			a_error = "the module has function calls: compile it with optimization";
			return findings;
		}
		for (const Instruction& point : context->module()->entry_points())
			for (Function& function : *context->module())
				if (function.result_id() == point.GetSingleWordInOperand(1) && function.begin() != function.end())
					FunctionCheck(*context, function, spv::ExecutionModel(point.GetSingleWordInOperand(0)), point.GetInOperand(2).AsString(), findings).Run();
		return findings;
	}

	std::string_view Name(Hazard a_hazard)
	{
		return a_hazard == Hazard::EqualityGuard ? "equality-guard" : "nonuniform-store";
	}

	std::string_view Name(Level a_level)
	{
		return a_level == Level::Error ? "error" : "warning";
	}
}
