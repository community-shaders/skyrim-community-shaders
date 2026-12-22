#include "ShaderCheck.h"

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>

#if defined(_MSC_VER)
#	pragma warning(push, 0)
#endif
#include "source/opcode.h"
#include "source/opt/build_module.h"
#include "source/opt/inline_exhaustive_pass.h"
#include "source/opt/ir_context.h"
#include "source/opt/ssa_rewrite_pass.h"
#if defined(_MSC_VER)
#	pragma warning(pop)
#endif

namespace ShaderCheck
{
	namespace
	{
		/** @brief The source text DXC embeds with -Zi, by the OpString id of the file's name. */
		class Sources
		{
		public:
			Sources(spvtools::opt::IRContext& a_context, const Options& a_options) :
				options(a_options)
			{
				std::string* text = nullptr;
				for (const auto& inst : a_context.module()->debugs1()) {
					if (inst.opcode() == spv::Op::OpSource) {
						text = inst.NumInOperands() > 3 ? &files[inst.GetSingleWordInOperand(2)] : nullptr;
						if (text)
							*text = inst.GetInOperand(3).AsString();
					} else if (inst.opcode() == spv::Op::OpSourceContinued && text) {
						*text += inst.GetInOperand(0).AsString();
					}
				}
			}

			/** @brief The reason a comment at the line, or the one above, gives for allowing a_hazard there. */
			std::string Allowance(std::uint32_t a_file, const std::string& a_path, std::uint32_t a_line, std::string_view a_hazard) const
			{
				const auto found = files.find(a_file);
				const auto read = a_file && options.readSource ? options.readSource(a_path) : std::nullopt;
				if (!read && found == files.end())
					return {};
				const std::string marker = "shader-check: allow " + std::string(a_hazard) + ":";
				std::string_view text = read ? *read : found->second;
				for (std::uint32_t line = 1; line <= a_line && !text.empty(); ++line) {
					const auto end = text.find('\n');
					const std::string_view current = text.substr(0, end);
					text = end == text.npos ? std::string_view() : text.substr(end + 1);
					if (line + 1 < a_line)
						continue;
					if (const auto at = current.find(marker); at != current.npos) {
						std::string_view reason = current.substr(at + marker.size());
						const auto first = reason.find_first_not_of(" \t\r");
						const auto last = reason.find_last_not_of(" \t\r");
						if (first != reason.npos)
							return std::string(reason.substr(first, last - first + 1));
					}
				}
				return {};
			}

		private:
			const Options& options;
			std::unordered_map<std::uint32_t, std::string> files;
		};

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

		/**
		 * @brief A quick look at the words, without building the module: false when no Level::Error or Level::Warning can come of it.
		 * It lets the check run on every shader a game start loads. It only sees each form's outline, so true decides nothing.
		 */
		bool Suspicious(std::span<const std::uint32_t> a_spirv)
		{
			if (a_spirv.size() < 5 || a_spirv[0] != spv::MagicNumber)
				return true;
			bool fragment = false, perLane = false, writes = false;
			std::unordered_set<std::uint32_t> nonZero;    // constants a branch or a comparison can take for true
			std::unordered_set<std::uint32_t> constants;  // integer and bool constants
			std::unordered_set<std::uint32_t> phis;       // this block's phis with such a constant, or one of an earlier phi
			std::unordered_set<std::uint32_t> anyPhi;
			std::unordered_set<std::uint32_t> decided;                // this block's conditions made of those phis
			std::unordered_set<std::uint32_t> scalars, localScalars;  // the bool and integer types, and pointers to a local of one
			for (std::size_t at = 5; at < a_spirv.size();) {
				const std::uint32_t count = a_spirv[at] >> 16;
				const Op op = Op(a_spirv[at] & 0xFFFFu);
				if (count == 0 || at + count > a_spirv.size())
					return true;
				const std::uint32_t* words = &a_spirv[at];
				at += count;
				switch (op) {
				case Op::OpEntryPoint:
					fragment |= count > 1 && spv::ExecutionModel(words[1]) == spv::ExecutionModel::Fragment;
					break;
				case Op::OpDecorate:
					perLane |= count > 2 && spv::Decoration(words[2]) == spv::Decoration::NonUniform;
					break;
				case Op::OpConstantTrue:
					nonZero.insert(words[2]);
					constants.insert(words[2]);
					break;
				case Op::OpConstantFalse:
				case Op::OpConstantNull:
					constants.insert(words[2]);
					break;
				case Op::OpConstant:
					constants.insert(words[2]);
					break;
				case Op::OpTypeBool:
				case Op::OpTypeInt:
					scalars.insert(words[1]);
					break;
				case Op::OpTypePointer:
					if (spv::StorageClass(words[2]) == spv::StorageClass::Function && scalars.contains(words[3]))
						localScalars.insert(words[1]);
					break;
				case Op::OpFunctionCall:
					return true;
				case Op::OpVariable:
					// A local that DXC did not turn into values, in a build without optimization: only the whole check does that. An array
					// stays a local in every build.
					if (localScalars.contains(words[1]))
						return true;
					break;
				case Op::OpLabel:
					phis.clear();
					decided.clear();
					break;
				case Op::OpPhi:
					{
						bool fixed = false, truth = false;
						for (std::uint32_t i = 3; i + 1 < count; i += 2) {
							fixed |= constants.contains(words[i]) || anyPhi.contains(words[i]);
							truth |= nonZero.contains(words[i]) || anyPhi.contains(words[i]);
						}
						if (fixed)
							phis.insert(words[2]);
						if (truth)
							decided.insert(words[2]);
						anyPhi.insert(words[2]);
						break;
					}
				case Op::OpIEqual:
				case Op::OpINotEqual:
				case Op::OpLogicalEqual:
				case Op::OpLogicalNotEqual:
					if (count == 5 && ((phis.contains(words[3]) && constants.contains(words[4])) || (phis.contains(words[4]) && constants.contains(words[3]))))
						decided.insert(words[2]);
					break;
				case Op::OpBranchConditional:
					if (decided.contains(words[1]))
						return true;
					break;
				case Op::OpStore:
				case Op::OpImageWrite:
				case Op::OpCopyMemory:
					writes = true;
					break;
				default:
					writes |= IsAtomic(op);
					break;
				}
			}
			return fragment && perLane && writes;
		}

		/** @brief One entry function of the module. */
		class FunctionCheck
		{
		public:
			FunctionCheck(IRContext& a_context, Function& a_function, spv::ExecutionModel a_model, std::string a_entryPoint, const Options& a_options, const Sources& a_sources, std::vector<Finding>& a_findings) :
				context(a_context), function(a_function), model(a_model), entryPoint(std::move(a_entryPoint)), options(a_options), sources(a_sources), findings(a_findings),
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
					if (block->terminator()->opcode() == Op::OpBranchConditional) {
						CheckMerge(*block);
						if (options.related)
							CheckFlat(*block);
					}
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
				if (cfg.preds(a_block.id()).size() >= 2 && a_block.begin()->opcode() == Op::OpPhi)
					return true;
				if (!options.related)
					return false;
				const Op op = defs.GetDef(a_block.terminator()->GetSingleWordInOperand(0))->opcode();
				return op == Op::OpLogicalOr || op == Op::OpLogicalAnd || op == Op::OpLogicalNot || op == Op::OpAny || op == Op::OpAll;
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

			/** @brief What follows from a condition being a_value: the condition's own value, and what it says equals a constant. */
			void Assume(std::uint32_t a_condition, bool a_value, bool a_throughNot, std::vector<Assumed>& a_out) const
			{
				const Instruction* def = defs.GetDef(a_condition);
				if (def->opcode() == Op::OpUndef || Constant(a_condition))
					return;
				a_out.push_back({ Number(a_condition), def, true });
				switch (def->opcode()) {
				case Op::OpLogicalNot:
					if (a_throughNot)
						Assume(def->GetSingleWordInOperand(0), !a_value, a_throughNot, a_out);
					break;
				case Op::OpLogicalOr:
				case Op::OpLogicalAnd:
					if (a_value == (def->opcode() == Op::OpLogicalAnd)) {
						Assume(def->GetSingleWordInOperand(0), a_value, a_throughNot, a_out);
						Assume(def->GetSingleWordInOperand(1), a_value, a_throughNot, a_out);
					}
					break;
				case Op::OpIEqual:
				case Op::OpINotEqual:
				case Op::OpLogicalEqual:
				case Op::OpLogicalNotEqual:
					if (a_value == (def->opcode() == Op::OpIEqual || def->opcode() == Op::OpLogicalEqual))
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
				for (const bool side : { false, true }) {
					// What the merge's condition is when this side of the head ran.
					std::optional<std::uint64_t> decided;
					bool known = true, any = false;
					for (const std::uint32_t pred : cfg.preds(a_merge.id())) {
						const BasicBlock* from = cfg.block(pred);
						const bool direct = from == head && sides[side] == a_merge.id();
						const bool through = from != head && sides[side] != a_merge.id() && OnlyFrom(sides[side], *head) && dominators.Dominates(sides[side], pred);
						if (!direct && !through)
							continue;
						const auto value = ValueFrom(condition, a_merge, pred);
						known &= value && (!decided || *decided == *value);
						decided = value;
						any = true;
					}
					if (!any || !known || !decided)
						continue;
					const bool taken = *decided != 0;
					// The other successor: this side of the head never gets there.
					const BasicBlock* after = OnlyFrom(successors[!taken], a_merge);
					if (!after)
						continue;
					const std::uint32_t test = head->terminator()->GetSingleWordInOperand(0);
					// An explicit OpLogicalNot, at the head or the merge, gave correct code.
					const bool negated = defs.GetDef(test)->opcode() == Op::OpLogicalNot || defs.GetDef(condition)->opcode() == Op::OpLogicalNot;
					const bool fails = !side && taken && !negated;
					if (!fails && !options.related)
						continue;
					std::vector<Assumed> assumed;
					Assume(test, side, !fails, assumed);
					// A related form reports equality tests only: reusing a plain condition behind its own test is everywhere.
					if (!fails)
						std::erase_if(assumed, [](const Assumed& a_entry) { return a_entry.whole; });
					if (assumed.empty())
						continue;
					if (const Use use = FindUse(*after, assumed); use.inst)
						ReportGuard(fails ? Level::Error : Level::Related, *branch, use);
				}
			}

			/** @brief Tests joined by bitwise logic, `any` or `all` before one branch. */
			void CheckFlat(BasicBlock& a_block)
			{
				const Instruction* branch = a_block.terminator();
				const std::uint32_t successors[2] = { branch->GetSingleWordInOperand(2), branch->GetSingleWordInOperand(1) };
				if (successors[0] == successors[1])
					return;
				for (const bool value : { false, true }) {
					// In the successor where the joined tests all failed, each test's opposite is what a wrong compile would assume.
					std::vector<Assumed> assumed;
					int tests = 0;
					Leaves(branch->GetSingleWordInOperand(0), value, assumed, tests);
					if (tests < 2 || assumed.empty())
						continue;
					const BasicBlock* after = OnlyFrom(successors[value], a_block);
					if (!after)
						continue;
					if (const Use use = FindUse(*after, assumed); use.inst)
						ReportGuard(Level::Related, *branch, use);
				}
			}

			/** @brief The single tests that must all have the value a_value for a_condition to have it, as what each says when it has the other. */
			void Leaves(std::uint32_t a_condition, bool a_value, std::vector<Assumed>& a_out, int& a_tests) const
			{
				const Instruction* def = defs.GetDef(a_condition);
				switch (def->opcode()) {
				case Op::OpLogicalNot:
					return Leaves(def->GetSingleWordInOperand(0), !a_value, a_out, a_tests);
				case Op::OpLogicalOr:
				case Op::OpLogicalAnd:
					if (a_value == (def->opcode() == Op::OpLogicalAnd)) {
						Leaves(def->GetSingleWordInOperand(0), a_value, a_out, a_tests);
						Leaves(def->GetSingleWordInOperand(1), a_value, a_out, a_tests);
						return;
					}
					break;
				case Op::OpAny:
				case Op::OpAll:
					if (a_value == (def->opcode() == Op::OpAll)) {
						const Instruction* vector = defs.GetDef(def->GetSingleWordInOperand(0));
						if (vector->opcode() == (a_value ? Op::OpINotEqual : Op::OpIEqual)) {
							a_tests += 2;
							for (std::uint32_t operand = 0; operand < 2; ++operand)
								VectorValue(vector->GetSingleWordInOperand(operand), vector, a_out);
							return;
						}
					}
					break;
				default:
					break;
				}
				++a_tests;
				std::vector<Assumed> assumed;
				Assume(a_condition, !a_value, true, assumed);
				for (const Assumed& entry : assumed)
					if (!entry.whole)
						a_out.push_back(entry);
			}

			void VectorValue(std::uint32_t a_id, const Instruction* a_test, std::vector<Assumed>& a_out) const
			{
				const Instruction* def = defs.GetDef(a_id);
				if (spvOpcodeIsConstant(def->opcode()))
					return;
				a_out.push_back({ Number(a_id), a_test, false });
				if (def->opcode() == Op::OpCompositeConstruct)
					def->ForEachInId([&](const std::uint32_t* a_part) {
						if (*a_part != def->type_id() && !Constant(*a_part))
							a_out.push_back({ Number(*a_part), a_test, false });
					});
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

			void ReportGuard(Level a_level, const Instruction& a_branch, const Use& a_use)
			{
				Finding finding{ Hazard::EqualityGuard, a_level, entryPoint, std::string(StageName(model)) };
				std::uint32_t file = Locate(*a_use.assumed->test, finding.file, finding.line);
				if (!file)
					file = Locate(a_branch, finding.file, finding.line);
				finding.allowed = sources.Allowance(file, finding.file, finding.line, Name(finding.hazard));
				Locate(*a_use.inst, finding.useFile, finding.useLine);
				if (a_level == Level::Error) {
					finding.message = a_use.assumed->whole ? std::string(
																 "the first test of an `||` is used again past the exit or branch it guards. This is risky for AMD's RDNA2 "
																 "compiler, which can take the wrong result for it there") :
					                                         "a value tested for equality with " + ConstantText(*a_use.assumed->test) +
					                                             " first in an `||` is used past the exit or branch it guards. This is risky for AMD's RDNA2 compiler, "
					                                             "which can take it for that constant there";
					finding.message += ". Use one unsigned compare, or a select in place of the guard (docs/development/shader-rules.md, Early exits)";
				} else {
					finding.message = "a value tested for equality with " + ConstantText(*a_use.assumed->test) +
					                  " together with another test is used past the guard. This is close to a form that is risky for AMD's RDNA2 compiler";
				}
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
						const std::uint32_t file = Locate(inst, finding.file, finding.line);
						finding.allowed = sources.Allowance(file, finding.file, finding.line, Name(finding.hazard));
						finding.message = std::string(IsAtomic(op) ? "an atomic" : "a store") +
						                  " in a pixel stage goes through a descriptor marked NonUniform. This is risky for AMD's GCN compiler (Vega and older), which loops over the lanes' descriptors, "
						                  "endlessly when the first lane is a helper lane" +
						                  (early ? ", which this stage's early depth tests make common" : "") +
						                  ". Use a uniform index, such as DeviceStoreUniform (docs/development/shader-rules.md, Store through a shared descriptor)";
						Add(std::move(finding));
					}
			}

			// Output

			/** @brief Sets where a_inst is in the source. The id of the file's name, or 0 without debug info. */
			std::uint32_t Locate(const Instruction& a_inst, std::string& a_file, std::uint32_t& a_line) const
			{
				const Instruction* line = nullptr;
				for (const Instruction& entry : a_inst.dbg_line_insts())
					if (entry.opcode() == Op::OpLine)
						line = &entry;
				if (!line)
					return 0;
				a_file = defs.GetDef(line->GetSingleWordInOperand(0))->GetInOperand(0).AsString();
				a_line = line->GetSingleWordInOperand(1);
				return line->GetSingleWordInOperand(0);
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
			const Options& options;
			const Sources& sources;
			std::vector<Finding>& findings;
			spvtools::opt::analysis::DefUseManager& defs;
			spvtools::opt::CFG& cfg;
			spvtools::opt::DominatorAnalysis& dominators;
			std::vector<BasicBlock*> blocks;  // the reachable ones, a dominator before what it dominates
			std::unordered_map<std::uint32_t, std::uint32_t> numbers;
		};
	}

	std::vector<Finding> Check(std::span<const std::uint32_t> a_spirv, const Options& a_options, std::string& a_error)
	{
		a_error.clear();
		std::vector<Finding> findings;
		if (!a_options.related && !Suspicious(a_spirv))
			return findings;
		std::string messages;
		const auto context = spvtools::BuildModule(SPV_ENV_VULKAN_1_3, [&](spv_message_level_t a_level, const char*, const spv_position_t&, const char* a_message) {
			if (a_level <= SPV_MSG_ERROR && a_message)
				messages += (messages.empty() ? "" : "; ") + std::string(a_message); }, a_spirv.data(), a_spirv.size());
		if (!context) {
			a_error = messages.empty() ? "not a SPIR-V module" : messages;
			return findings;
		}
		// DXC inlines and rewrites to SSA itself, except in builds without optimization.
		bool calls = false, locals = false;
		for (Function& function : *context->module())
			function.ForEachInst([&](const Instruction* a_inst) {
				calls |= a_inst->opcode() == Op::OpFunctionCall;
				locals |= a_inst->opcode() == Op::OpVariable;
			});
		using Status = spvtools::opt::Pass::Status;
		if ((calls && spvtools::opt::InlineExhaustivePass().Run(context.get()) == Status::Failure) ||
			((calls || locals) && spvtools::opt::SSARewritePass().Run(context.get()) == Status::Failure)) {
			a_error = messages.empty() ? "the module could not be inlined" : messages;
			return findings;
		}
		const Sources sources(*context, a_options);
		for (const Instruction& point : context->module()->entry_points())
			for (Function& function : *context->module())
				if (function.result_id() == point.GetSingleWordInOperand(1) && function.begin() != function.end())
					FunctionCheck(*context, function, spv::ExecutionModel(point.GetSingleWordInOperand(0)), point.GetInOperand(2).AsString(), a_options, sources, findings).Run();
		return findings;
	}

	std::string_view Name(Hazard a_hazard)
	{
		return a_hazard == Hazard::EqualityGuard ? "equality-guard" : "nonuniform-store";
	}

	std::string_view Name(Level a_level)
	{
		return a_level == Level::Error ? "error" : a_level == Level::Warning ? "warning" :
		                                                                       "related";
	}
}
