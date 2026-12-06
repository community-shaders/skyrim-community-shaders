#include "FxRewrite.h"

#include <tree_sitter/api.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <map>
#include <memory>
#include <set>
#include <unordered_map>

extern "C" const TSLanguage* tree_sitter_hlsl();

namespace OrgFx
{
	namespace
	{
		/** @brief Replaces [begin, end) with text; an insertion has begin == end. */
		struct Edit
		{
			std::uint32_t begin = 0;
			std::uint32_t end = 0;
			std::string text;
		};

		struct LocalValue
		{
			std::string name;
			std::string declaration;  // the parameter it becomes: its type and declarator, as "float3 color" or "float w[4]"
			std::uint32_t begin = 0;  // where it is declared
		};

		struct Member
		{
			std::string name;
			std::string type;
			bool array = false;
		};

		struct StructInfo
		{
			std::vector<Member> members;
			bool ok = true;          // every member understood
			bool ambiguous = false;  // more than one struct by this name
			bool holdsObject = false;
		};

		bool IsObjectType(std::string_view a_type)
		{
			static constexpr std::string_view kPrefixes[] = { "Texture", "RWTexture", "Buffer", "RWBuffer", "StructuredBuffer", "RWStructuredBuffer",
				"AppendStructuredBuffer", "ConsumeStructuredBuffer", "ByteAddressBuffer", "RWByteAddressBuffer", "SamplerState",
				"SamplerComparisonState", "sampler" };
			return std::ranges::any_of(kPrefixes, [&](std::string_view p) { return a_type.starts_with(p); });
		}

		class Rewriter
		{
		public:
			explicit Rewriter(std::string_view a_text) :
				text(a_text) {}

			DxcRewrite Run()
			{
				DxcRewrite out;
				out.text = std::string(text);
				std::unique_ptr<TSParser, decltype(&ts_parser_delete)> parser(ts_parser_new(), &ts_parser_delete);
				if (!ts_parser_set_language(parser.get(), tree_sitter_hlsl())) {
					out.diagnostics.push_back({ Severity::Info, 0, "the HLSL grammar does not match the tree-sitter runtime; nothing rewritten" });
					return out;
				}
				std::unique_ptr<TSTree, decltype(&ts_tree_delete)> tree(
					ts_parser_parse_string(parser.get(), nullptr, text.data(), static_cast<std::uint32_t>(text.size())), &ts_tree_delete);
				if (!tree) {
					out.diagnostics.push_back({ Severity::Info, 0, "the text could not be parsed; nothing rewritten" });
					return out;
				}
				diagnostics = &out.diagnostics;
				const TSNode root = ts_tree_root_node(tree.get());
				CollectStructs(root);
				Walk(root, [&](TSNode a_node) {
					if (Type(a_node) == "function_definition") {
						if (ts_node_has_error(a_node)) {
							if (const auto body = Field(a_node, "body"); !ts_node_is_null(body) && NeedsLook(body))
								Note(a_node, std::format("'{}' did not parse cleanly; its code is left as it is", FunctionName(a_node)));
						} else {
							RewriteCaptures(a_node, out.capturesRewritten);
							RewriteInitializers(a_node, out.initializersRewritten);
						}
						return false;  // a local class's methods are handled with their enclosing function
					}
					return true;
				});
				out.text = Apply();
				return out;
			}

		private:
			std::string_view text;
			std::vector<Diagnostic>* diagnostics = nullptr;
			std::vector<Edit> edits;
			std::unordered_map<std::string, StructInfo> structs;

			// Nodes.

			std::string_view Text(TSNode a_node) const { return text.substr(ts_node_start_byte(a_node), ts_node_end_byte(a_node) - ts_node_start_byte(a_node)); }
			static std::string_view Type(TSNode a_node) { return ts_node_type(a_node); }
			static std::uint32_t Line(TSNode a_node) { return ts_node_start_point(a_node).row + 1; }
			static TSNode Field(TSNode a_node, const char* a_field) { return ts_node_child_by_field_name(a_node, a_field, static_cast<std::uint32_t>(std::strlen(a_field))); }

			static std::vector<TSNode> Fields(TSNode a_node, const char* a_field)
			{
				std::vector<TSNode> found;
				const auto count = ts_node_child_count(a_node);
				for (std::uint32_t i = 0; i < count; ++i)
					if (const char* name = ts_node_field_name_for_child(a_node, i); name && std::strcmp(name, a_field) == 0)
						found.push_back(ts_node_child(a_node, i));
				return found;
			}

			/** @brief Pre-order; a_visit returns whether to descend. */
			template <class Visit>
			static void Walk(TSNode a_node, Visit&& a_visit)
			{
				if (!a_visit(a_node))
					return;
				const auto count = ts_node_child_count(a_node);
				for (std::uint32_t i = 0; i < count; ++i)
					Walk(ts_node_child(a_node, i), a_visit);
			}

			bool HasChild(TSNode a_node, std::string_view a_type, std::string_view a_text) const
			{
				const auto count = ts_node_child_count(a_node);
				for (std::uint32_t i = 0; i < count; ++i) {
					const auto child = ts_node_child(a_node, i);
					if (Type(child) == a_type && Text(child) == a_text)
						return true;
				}
				return false;
			}

			/** @brief The identifier a declarator declares, through array and init declarators; null when there is none. */
			static TSNode DeclaredName(TSNode a_declarator)
			{
				for (TSNode d = a_declarator; !ts_node_is_null(d);) {
					const auto type = Type(d);
					if (type == "identifier" || type == "field_identifier")
						return d;
					d = Field(d, "declarator");
				}
				return {};
			}

			static TSNode FunctionDeclarator(TSNode a_definition)
			{
				for (TSNode d = Field(a_definition, "declarator"); !ts_node_is_null(d); d = Field(d, "declarator"))
					if (Type(d) == "function_declarator")
						return d;
				return {};
			}

			std::string FunctionName(TSNode a_definition) const
			{
				const auto declarator = FunctionDeclarator(a_definition);
				const auto name = ts_node_is_null(declarator) ? TSNode{} : Field(declarator, "declarator");
				return ts_node_is_null(name) ? std::string("?") : std::string(Text(name));
			}

			/**
			* @brief Whether a body holds a construct a rewrite would look at, so an unparsed one is worth a note. FX technique blocks
			* also parse as broken function definitions, and hold none of these.
			*/
			bool NeedsLook(TSNode a_body) const
			{
				const auto body = Text(a_body);
				return body.find("class ") != std::string_view::npos || body.find("struct ") != std::string_view::npos || body.find("= {") != std::string_view::npos ||
				       body.find("={") != std::string_view::npos;
			}

			void Note(TSNode a_node, std::string a_message) { diagnostics->push_back({ Severity::Info, Line(a_node), std::move(a_message) }); }

			// The values a scope declares: parameters and locals, with the text each becomes as a parameter.

			void AddValue(std::vector<LocalValue>& a_values, TSNode a_type, TSNode a_declarator) const
			{
				TSNode declarator = a_declarator;
				if (Type(declarator) == "init_declarator")
					declarator = Field(declarator, "declarator");
				const auto name = DeclaredName(declarator);
				if (ts_node_is_null(name) || ts_node_is_null(a_type))
					return;
				a_values.push_back({ std::string(Text(name)), std::format("{} {}", Text(a_type), Text(declarator)), ts_node_start_byte(name) });
			}

			void AddParameters(std::vector<LocalValue>& a_values, TSNode a_definition) const
			{
				const auto declarator = FunctionDeclarator(a_definition);
				const auto parameters = ts_node_is_null(declarator) ? TSNode{} : Field(declarator, "parameters");
				if (ts_node_is_null(parameters))
					return;
				const auto count = ts_node_named_child_count(parameters);
				for (std::uint32_t i = 0; i < count; ++i) {
					const auto parameter = ts_node_named_child(parameters, i);
					if (Type(parameter) == "parameter_declaration")
						AddValue(a_values, Field(parameter, "type"), Field(parameter, "declarator"));
				}
			}

			/** @brief The locals declared in a_body, not counting those of local classes. */
			void AddLocals(std::vector<LocalValue>& a_values, TSNode a_body) const
			{
				Walk(a_body, [&](TSNode a_node) {
					const auto type = Type(a_node);
					if (type == "class_specifier" || type == "struct_specifier" || type == "function_definition")
						return false;
					if (type == "declaration") {
						const auto declaredType = Field(a_node, "type");
						for (const auto& declarator : Fields(a_node, "declarator"))
							AddValue(a_values, declaredType, declarator);
					}
					return true;
				});
			}

			// Rewrite 1: a local class's static methods that read the enclosing function's values.

			void RewriteCaptures(TSNode a_function, std::uint32_t& a_count)
			{
				const auto body = Field(a_function, "body");
				if (ts_node_is_null(body))
					return;
				std::vector<TSNode> classes;
				Walk(body, [&](TSNode a_node) {
					const auto type = Type(a_node);
					if ((type == "class_specifier" || type == "struct_specifier") && !ts_node_is_null(Field(a_node, "body"))) {
						classes.push_back(a_node);
						return false;
					}
					return type != "function_definition";
				});
				if (classes.empty())
					return;

				std::vector<LocalValue> enclosing;
				AddParameters(enclosing, a_function);
				AddLocals(enclosing, body);
				const auto functionName = FunctionName(a_function);
				for (const auto& cls : classes) {
					const auto className = std::string(Text(Field(cls, "name")));
					const auto members = Field(cls, "body");
					std::map<std::string, std::vector<TSNode>> methods;
					const auto count = ts_node_named_child_count(members);
					for (std::uint32_t i = 0; i < count; ++i)
						if (const auto member = ts_node_named_child(members, i); Type(member) == "function_definition")
							methods[FunctionName(member)].push_back(member);
					for (const auto& [name, overloads] : methods)
						RewriteMethod(a_function, functionName, cls, className, name, overloads, enclosing, a_count);
				}
			}

			void RewriteMethod(TSNode a_function, const std::string& a_functionName, TSNode a_class, const std::string& a_className, const std::string& a_name,
				const std::vector<TSNode>& a_overloads, const std::vector<LocalValue>& a_enclosing, std::uint32_t& a_count)
			{
				const TSNode method = a_overloads.front();
				const auto methodBody = Field(method, "body");
				if (ts_node_is_null(methodBody))
					return;

				// What the method declares itself, and the enclosing values it reads.
				std::vector<LocalValue> own;
				AddParameters(own, method);
				AddLocals(own, methodBody);
				std::set<std::string> ownNames;
				for (const auto& v : own)
					ownNames.insert(v.name);
				const auto classBegin = ts_node_start_byte(a_class);
				std::set<std::string> read;
				std::string written;
				Walk(methodBody, [&](TSNode a_node) {
					if (Type(a_node) != "identifier")
						return true;
					const auto parent = ts_node_parent(a_node);
					if (Type(parent) == "qualified_identifier")
						return false;
					const std::string name(Text(a_node));
					if (ownNames.contains(name))
						return false;
					if (!std::ranges::any_of(a_enclosing, [&](const LocalValue& v) { return v.name == name && v.begin < classBegin; }))
						return false;
					read.insert(name);
					const auto parentType = Type(parent);
					const bool assigned = parentType == "assignment_expression" && ts_node_eq(Field(parent, "left"), a_node);
					if (assigned || parentType == "update_expression")
						written = name;
					return false;
				});
				if (read.empty())
					return;

				const auto where = std::format("'{}::{}' in '{}'", a_className, a_name, a_functionName);
				if (a_overloads.size() > 1)
					return Note(method, std::format("{} reads the function's values but has overloads; left as it is", where));
				if (!HasChild(method, "storage_class_specifier", "static"))
					return Note(method, std::format("{} reads the function's values but is not static; left as it is", where));
				if (!written.empty())
					return Note(method, std::format("{} writes the function's '{}'; left as it is", where, written));

				// The calls: Class::method(...) in the function, and none the rewrite cannot see.
				std::vector<TSNode> calls;
				bool unseen = false;
				Walk(Field(a_function, "body"), [&](TSNode a_node) {
					if (Type(a_node) != "call_expression")
						return true;
					const auto callee = Field(a_node, "function");
					const bool insideClass = ts_node_start_byte(a_node) >= classBegin && ts_node_end_byte(a_node) <= ts_node_end_byte(a_class);
					if (Type(callee) == "qualified_identifier" && Text(Field(callee, "scope")) == a_className && Text(Field(callee, "name")) == a_name) {
						if (insideClass)
							unseen = true;
						else
							calls.push_back(a_node);
					} else if ((Type(callee) == "identifier" && insideClass && Text(callee) == a_name) ||
							   (Type(callee) == "field_expression" && Text(Field(callee, "field")) == a_name))
						unseen = true;
					return true;
				});
				if (unseen)
					return Note(method, std::format("{} is called from inside its class or through an instance; left as it is", where));

				// The values as parameters, in the order the function declares them.
				std::string parameters, arguments;
				for (const auto& v : a_enclosing)
					if (read.contains(v.name) && v.begin < classBegin && arguments.find(std::format(", {},", v.name)) == std::string::npos) {
						parameters += ", " + v.declaration;
						arguments += ", " + v.name;
					}
				const auto parameterList = Field(FunctionDeclarator(method), "parameters");
				const bool noParameters = ts_node_named_child_count(parameterList) == 0;
				if (!noParameters && ts_node_named_child_count(parameterList) == 1 && Text(ts_node_named_child(parameterList, 0)) == "void")
					return Note(method, std::format("{} takes (void); left as it is", where));
				edits.push_back({ ts_node_end_byte(parameterList) - 1, ts_node_end_byte(parameterList) - 1, noParameters ? parameters.substr(2) : parameters });
				for (const auto& call : calls) {
					const auto args = Field(call, "arguments");
					const auto at = ts_node_end_byte(args) - 1;
					edits.push_back({ at, at, ts_node_named_child_count(args) == 0 ? arguments.substr(2) : arguments });
				}
				Note(method, std::format("{} reads {} of the function; they are passed as parameters ({} calls)", where, arguments.substr(2), calls.size()));
				++a_count;
			}

			// Rewrite 2: brace initializers of structs that hold a texture or sampler.

			void CollectStructs(TSNode a_root)
			{
				Walk(a_root, [&](TSNode a_node) {
					const auto type = Type(a_node);
					if (type != "struct_specifier" && type != "class_specifier")
						return true;
					const auto name = Field(a_node, "name");
					const auto body = Field(a_node, "body");
					if (ts_node_is_null(name) || ts_node_is_null(body))
						return true;
					StructInfo info;
					info.ok = !ts_node_has_error(a_node);
					const auto count = ts_node_named_child_count(body);
					for (std::uint32_t i = 0; i < count; ++i) {
						const auto field = ts_node_named_child(body, i);
						if (Type(field) != "field_declaration" || HasChild(field, "storage_class_specifier", "static"))
							continue;
						const auto fieldType = Field(field, "type");
						for (const auto& declarator : Fields(field, "declarator")) {
							const auto declared = DeclaredName(declarator);
							if (ts_node_is_null(declared) || ts_node_is_null(fieldType)) {
								info.ok = false;
								continue;
							}
							info.members.push_back({ std::string(Text(declared)), std::string(Text(fieldType)), Type(declarator) != Type(declared) });
						}
					}
					auto [it, added] = structs.try_emplace(std::string(Text(name)), std::move(info));
					if (!added)
						it->second.ambiguous = true;
					return true;
				});
				// Holding an object, through members that are structs that do.
				for (bool changed = true; changed;) {
					changed = false;
					for (auto& [name, info] : structs)
						if (!info.holdsObject && std::ranges::any_of(info.members, [&](const Member& m) {
								if (IsObjectType(m.type))
									return true;
								const auto found = structs.find(m.type);
								return found != structs.end() && found->second.holdsObject;
							})) {
							info.holdsObject = true;
							changed = true;
						}
				}
			}

			void RewriteInitializers(TSNode a_function, std::uint32_t& a_count)
			{
				const auto body = Field(a_function, "body");
				if (ts_node_is_null(body))
					return;
				Walk(body, [&](TSNode a_node) {
					if (Type(a_node) != "declaration")
						return true;
					const auto typeNode = Field(a_node, "type");
					const auto found = ts_node_is_null(typeNode) ? structs.end() : structs.find(std::string(Text(typeNode)));
					if (found == structs.end() || !found->second.holdsObject)
						return false;
					const auto declarators = Fields(a_node, "declarator");
					const bool braced = std::ranges::any_of(declarators, [&](TSNode d) {
						return Type(d) == "init_declarator" && Type(Field(d, "value")) == "initializer_list";
					});
					if (!braced)
						return false;
					const auto& info = found->second;
					const auto where = std::format("the '{}' initializer", found->first);
					if (info.ambiguous || !info.ok)
						return Note(a_node, std::format("{}: the struct has more than one definition or a member the rewrite does not read; left as it is", where)), false;
					if (declarators.size() != 1 || HasChild(a_node, "type_qualifier", "const") || ts_node_named_child_count(a_node) > 2)
						return Note(a_node, std::format("{} declares more than one value, or a const or static one; left as it is", where)), false;
					const auto values = Field(declarators.front(), "value");
					const auto elements = ts_node_named_child_count(values);
					const bool simple = std::ranges::none_of(info.members, [&](const Member& m) { return m.array || structs.contains(m.type); });
					bool nested = false;
					for (std::uint32_t i = 0; i < elements; ++i)
						nested |= Type(ts_node_named_child(values, i)) == "initializer_list";
					if (!simple || nested || elements != info.members.size())
						return Note(a_node, std::format("{} has {} values for {} members, or nested braces, arrays or struct members; left as it is", where, elements, info.members.size())), false;

					const auto declarator = Field(declarators.front(), "declarator");
					const auto name = std::string(Text(DeclaredName(declarator)));
					std::string replacement = std::format("{} {};", Text(typeNode), Text(declarator));
					for (std::uint32_t i = 0; i < elements; ++i)
						replacement += std::format(" {}.{} = ({});", name, info.members[i].name, Text(ts_node_named_child(values, i)));
					edits.push_back({ ts_node_start_byte(a_node), ts_node_end_byte(a_node), std::move(replacement) });
					Note(a_node, std::format("{} for '{}' is assigned member by member", where, name));
					++a_count;
					return false;
				});
			}

			/** @brief The edits applied. A replacement keeps the lines it covered; one that holds an insertion is dropped. */
			std::string Apply()
			{
				std::vector<Edit> kept;
				for (auto& e : edits) {
					if (e.begin != e.end && std::ranges::any_of(edits, [&](const Edit& o) { return &o != &e && o.begin == o.end && o.begin > e.begin && o.begin < e.end; })) {
						diagnostics->push_back({ Severity::Info, 0, "an initializer that holds a rewritten call is left as it is" });
						continue;
					}
					if (e.begin != e.end) {
						const auto covered = std::count(text.begin() + e.begin, text.begin() + e.end, '\n');
						const auto written = std::count(e.text.begin(), e.text.end(), '\n');
						e.text.append(static_cast<std::size_t>(std::max<std::ptrdiff_t>(0, covered - written)), '\n');
					}
					kept.push_back(std::move(e));
				}
				std::ranges::stable_sort(kept, {}, &Edit::begin);
				std::string out;
				out.reserve(text.size() + 256);
				std::uint32_t at = 0;
				for (const auto& e : kept) {
					out.append(text.substr(at, e.begin - at));
					out.append(e.text);
					at = e.end;
				}
				out.append(text.substr(at));
				return out;
			}
		};
	}

	DxcRewrite RewriteForDxc(std::string_view a_text)
	{
		return Rewriter(a_text).Run();
	}
}
