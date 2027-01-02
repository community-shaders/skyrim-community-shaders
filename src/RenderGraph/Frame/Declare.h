#pragma once

#include "RenderGraph/Frame/Birth.h"
#include "RenderGraph/Frame/Placement.h"
#include "RenderGraph/Frame/Variables.h"
#include "Utils/Setting.h"

#include <d3d11.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <typeinfo>
#include <utility>
#include <variant>
#include <vector>

namespace GraphResources
{
	class Resource;
	class StructuredBuffer;
	class Texture2D;
	class Texture3D;
	struct Options;
}

namespace org
{
	class RenderGraph;
}

namespace FrameAnchors
{
	struct ClientDesc;
	enum class Anchor : std::uint32_t;
}

/**
* @brief How features declare textures, buffers, programs and clients: once, at setup, as functions of frame variables
* (Frame/Variables.h) and their own CS::Setting fields. When a dependency changes, the next revision (Frame/Revision.h) makes the
* new versions, programs and registrations off the render thread, and they all switch in at one Begin. In the frame, read sizes
* and values from Revision::Adopted(), not from live settings or a twin's Desc(). See docs/development/org-passes.md.
*/
namespace RenderGraph::Frame
{
	/** @brief What a declaration depends on. kNoVariable for a setting that is not bound, which a declaration refuses. */
	struct Dependency
	{
		std::uint32_t variable = org::services::kNoVariable;
	};

	template <class T>
	Dependency DependencyOf(Vars::Var<T> a_variable)
	{
		return { a_variable.index };
	}

	template <class T>
	Dependency DependencyOf(const CS::Setting<T>& a_setting)
	{
		static_assert(CS::kNoSetting == org::services::kNoVariable);
		return { a_setting.Id() };
	}

	inline Dependency DependencyOf(Dependency a_dependency) { return a_dependency; }

	using Dependencies = std::vector<Dependency>;

	/** @brief DependsOn(Vars::DisplaySize(), settings.gridSize, ...). A CS::Setting must be bound (CS::Setting::Bind). */
	template <class... D>
	Dependencies DependsOn(const D&... a_dependencies)
	{
		return { DependencyOf(a_dependencies)... };
	}

	/** @brief The values of one revision's variables. */
	class Inputs
	{
	public:
		template <class T>
		T Get(Vars::Var<T> a_variable) const
		{
			const T* value = Find(a_variable);
			return value ? *value : Vars::Written(a_variable);
		}

		template <class T>
		T Get(const CS::Setting<T>& a_setting) const
		{
			return SettingById<T>(a_setting.Id());
		}

		/** @brief For a function that must not hold the setting, since its owner may be replaced. */
		template <class T>
		T SettingById(CS::SettingVariableId a_id) const
		{
			return Get(Vars::Var<CS::SettingValue>{ a_id }).template As<T>();
		}

		/** @brief Null when the values are the newest written ones, or were taken before the variable was declared. */
		template <class T>
		const T* Find(Vars::Var<T> a_variable) const
		{
			CheckRead(a_variable.index);
			return snapshot && a_variable.index < snapshot->Size() ? &snapshot->Get(a_variable) : nullptr;
		}

		/** @brief Null for the newest written values. */
		explicit Inputs(const org::services::VariableSnapshot* a_snapshot) :
			snapshot(a_snapshot) {}

		/**
		 * @brief For a declaration's own functions. Reading a variable outside a_declared is logged as an error under a_reader, since its
		 * change would not evaluate the declaration again. Both must outlive the Inputs.
		 */
		Inputs(const org::services::VariableSnapshot* a_snapshot, const std::vector<std::uint32_t>& a_declared, std::string_view a_reader) :
			snapshot(a_snapshot), declared(&a_declared), reader(a_reader) {}

		const org::services::VariableSnapshot* Snapshot() const { return snapshot; }

	private:
		/** @brief Fatal for a setting that is not bound. */
		void CheckRead(std::uint32_t a_index) const;

		const org::services::VariableSnapshot* snapshot = nullptr;
		const std::vector<std::uint32_t>* declared = nullptr;
		std::string_view reader;
	};

	namespace Detail
	{
		struct ResourceDeclaration;
		struct ClientDeclaration;
	}

	/** @brief A declared texture or buffer. Keep it for as long as the feature uses it. Render thread. */
	template <class Twin>
	class DeclaredTwin
	{
	public:
		DeclaredTwin() = default;

		/** @brief The twin that passes declare and register. Its extent changes only at adoption. */
		Twin& operator*() const { return *twin; }
		Twin* operator->() const { return twin; }
		Twin* Get() const { return twin; }
		explicit operator bool() const { return twin != nullptr; }

		const std::shared_ptr<Detail::ResourceDeclaration>& Declaration() const { return declaration; }

		DeclaredTwin(std::shared_ptr<Detail::ResourceDeclaration> a_declaration, Twin* a_twin) :
			declaration(std::move(a_declaration)), twin(a_twin) {}

	private:
		std::shared_ptr<Detail::ResourceDeclaration> declaration;
		Twin* twin = nullptr;
	};

	template <class Twin>
	using DeclaredTexture = DeclaredTwin<Twin>;
	using DeclaredTexture2D = DeclaredTexture<GraphResources::Texture2D>;
	using DeclaredTexture3D = DeclaredTexture<GraphResources::Texture3D>;
	/** @brief Passes declare its slot (BufferVersions()), never Graph(), so that a new element count needs no build. */
	using DeclaredBuffer = DeclaredTwin<GraphResources::StructuredBuffer>;

	/**
	* @brief Only the extent may change between revisions, and a 2D texture's ArraySize. A new ArraySize needs new graph builds, so it
	* takes a few frames longer.
	*/
	using Texture2DDescFn = std::function<D3D11_TEXTURE2D_DESC(const Inputs&)>;
	using Texture3DDescFn = std::function<D3D11_TEXTURE3D_DESC(const Inputs&)>;

	/** @brief A new count makes a new version even at the same extent, as a reset does. */
	using RenewFn = std::function<std::uint64_t(const Inputs&)>;

	/**
	* @brief Render owner, at setup. Makes a versioned twin that follows a_dependencies; a_desc and a_renew may read only those.
	* Never null: whatever cannot be made is fatal.
	*
	* A Transient texture is written before it is read in every frame, so its versions may share memory with other transients under
	* ORG's frame placement. It is graph-only and born undefined, and its readers need a writer in their own stage.
	*
	* With a birth that writes (Zero, Value), the first version comes with the first revision after this call.
	*/
	DeclaredTexture2D DeclareTexture2D(std::string a_name, Dependencies a_dependencies, Texture2DDescFn a_desc, const GraphResources::Options& a_options,
		RenewFn a_renew = {});
	DeclaredTexture3D DeclareTexture3D(std::string a_name, Dependencies a_dependencies, Texture3DDescFn a_desc, const GraphResources::Options& a_options,
		RenewFn a_renew = {});

	/** @brief When a declared texture exists. While it doesn't, it keeps its slot and published id at its smallest extent. Empty: always. */
	struct Existence
	{
		Dependencies dependencies;
		std::function<bool(const Inputs&)> on;
	};

	/** @brief True while all the settings are on. Keeps only their ids, since a feature object can be replaced later. */
	template <class... S>
	Existence ExistsWhen(const CS::Setting<bool>& a_setting, const S&... a_settings)
	{
		return { DependsOn(a_setting, a_settings...), [ids = std::array{ a_setting.Id(), a_settings.Id()... }](const Inputs& a_inputs) {
					return std::ranges::all_of(ids, [&](const auto a_id) { return a_inputs.SettingById<bool>(a_id); });
				} };
	}

	inline Existence ExistsWhen(Vars::Var<bool> a_variable)
	{
		return { DependsOn(a_variable), [a_variable](const Inputs& a_inputs) { return a_inputs.Get(a_variable); } };
	}

	/** @brief a_on may read only a_dependencies. */
	inline Existence ExistsWhen(Dependencies a_dependencies, std::function<bool(const Inputs&)> a_on)
	{
		return { std::move(a_dependencies), std::move(a_on) };
	}

	struct SizedDesc2D
	{
		Dependencies dependencies;
		Texture2DDescFn desc;
	};

	/** @brief a_desc at the display size divided by a_divisor, rounded up. */
	SizedDesc2D DisplaySized(D3D11_TEXTURE2D_DESC a_desc, std::uint32_t a_divisor = 1);

	/** @brief The same for the render size: for what the world draws before the upscale. */
	SizedDesc2D RenderSized(D3D11_TEXTURE2D_DESC a_desc, std::uint32_t a_divisor = 1);

	/** @brief A mip count of 0 (the whole chain) is fatal with an existence rule, since the chain would change with the extent. */
	DeclaredTexture2D DeclareTexture2D(std::string a_name, SizedDesc2D a_desc, const GraphResources::Options& a_options, Existence a_exists = {});

	DeclaredTexture2D DeclareTexture2D(std::string a_name, Dependencies a_dependencies, Texture2DDescFn a_desc, const GraphResources::Options& a_options,
		Existence a_exists);
	DeclaredTexture3D DeclareTexture3D(std::string a_name, Dependencies a_dependencies, Texture3DDescFn a_desc, const GraphResources::Options& a_options,
		Existence a_exists);

	/** @brief Only ByteWidth may change between revisions, by whole elements. */
	using BufferDescFn = std::function<D3D11_BUFFER_DESC(const Inputs&)>;

	/**
	* @brief Render owner, at setup. Like DeclareTexture2D, for a structured buffer. It may be born Zero, Unset or Undefined, and may not
	* be transient.
	*/
	DeclaredBuffer DeclareBuffer(std::string a_name, Dependencies a_dependencies, BufferDescFn a_desc, const GraphResources::Options& a_options);

	/** @brief Keep it for as long as the client follows its dependencies. Dropping it leaves the registration as it is. */
	class DeclaredClient
	{
	public:
		DeclaredClient() = default;
		explicit DeclaredClient(std::shared_ptr<Detail::ClientDeclaration> a_declaration) :
			declaration(std::move(a_declaration)) {}

		/** @brief Whether the newest revision evaluated has a registration. */
		bool Registered() const;

		/** @brief Whether the frame may run a registration: as Registered, and after a removal until the revision without it is adopted. */
		bool MayRun() const;

		explicit operator bool() const { return declaration != nullptr; }

		const std::shared_ptr<Detail::ClientDeclaration>& Declaration() const { return declaration; }

	private:
		std::shared_ptr<Detail::ClientDeclaration> declaration;
	};

	/**
	* @brief The registration a run uses now, with its state. Keep it for one frame at most. When it doesn't draw, Reason says why:
	* Unregistered means that the client's key is empty.
	*/
	template <class State>
	class Held
	{
	public:
		Held() = default;
		explicit Held(FrameAnchors::Placement a_placement) :
			state(std::static_pointer_cast<State>(std::const_pointer_cast<void>(a_placement.state))), placement(std::move(a_placement)) {}

		State* operator->() const { return state.get(); }
		template <class S = State>
			requires(!std::is_void_v<S>)
		S& operator*() const
		{
			return *state;
		}
		State* Get() const { return state.get(); }
		const std::shared_ptr<State>& Shared() const { return state; }
		/** @brief Whether a state is held, or for a client without one, whether its registration draws. */
		explicit operator bool() const
		{
			if constexpr (std::is_void_v<State>)
				return placement.draws;
			else
				return state != nullptr;
		}

		const FrameAnchors::Placement& Placement() const { return placement; }
		bool Draws() const { return placement.draws; }
		/** @brief A stage takes the work, but its schedule does not hold the client yet. */
		bool Lagging() const { return placement.InStage() && !placement.draws; }
		FrameAnchors::Reason Reason() const { return placement.reason; }
		/** @brief FrameAnchors::ClientDesc::generation, 0 when none is held. */
		std::uint64_t Generation() const { return placement.draws ? placement.generation : 0; }

	private:
		std::shared_ptr<State> state;
		FrameAnchors::Placement placement;
	};

	namespace Detail
	{
		using ErasedKey = std::shared_ptr<const void>;
		using ErasedState = std::shared_ptr<const void>;
		struct ClientFunctions
		{
			std::function<ErasedKey(const Inputs&)> key;  // null: no client
			std::function<bool(const void*, const void*)> equal;
			std::function<bool(const void*, FrameAnchors::ClientDesc&, ErasedState&)> make;  // false is fatal; no state for a client without one
			std::function<void(const void*, const ErasedState&)> adopted;                    // may be empty
		};
		DeclaredClient DeclareClient(std::string a_id, Dependencies a_dependencies, ClientFunctions a_functions);

		FrameAnchors::Placement PlacementOf(const ClientDeclaration* a_client, FrameAnchors::Anchor a_anchor);
		ErasedState AdoptedOf(const ClientDeclaration* a_client);

		template <class State>
		std::shared_ptr<State> StateOf(const ErasedState& a_state)
		{
			return std::static_pointer_cast<State>(std::const_pointer_cast<void>(a_state));
		}
	}

	/** @brief A client with a state per registration, kept until no build and no schedule holds that registration. */
	template <class State>
	class DeclaredClientOf : public DeclaredClient
	{
	public:
		DeclaredClientOf() = default;
		explicit DeclaredClientOf(DeclaredClient a_client) :
			DeclaredClient(std::move(a_client)) {}

		/** @brief Render owner. The registration a run of a_anchor uses now. With Count, any open stage that holds the client. */
		::RenderGraph::Frame::Held<State> Held(FrameAnchors::Anchor a_anchor) const
		{
			return ::RenderGraph::Frame::Held<State>(Detail::PlacementOf(Declaration().get(), a_anchor));
		}

		/** @brief Render thread. The state of the adopted revision's registration, or null when it has none. */
		std::shared_ptr<State> Adopted() const { return Detail::StateOf<State>(Detail::AdoptedOf(Declaration().get())); }
	};

	namespace Detail
	{
		template <class Key, class State>
		struct ClientCalls
		{
			using Make = std::function<std::shared_ptr<State>(const Key&, FrameAnchors::ClientDesc&)>;
			using Adopted = std::function<void(const Key&, State&)>;
		};

		template <class Key>
		struct ClientCalls<Key, void>
		{
			using Make = std::function<bool(const Key&, FrameAnchors::ClientDesc&)>;
			using Adopted = std::function<void(const Key&)>;
		};
	}

	/**
	* @brief Render owner, at setup: the one way to register a client. a_key gives what the registration depends on, or nothing for no
	* client. a_make fills the registration for a key, and with a State returns its state, such as its build or its passes' shapes.
	* A new key registers the client again when a revision starts, and the revision waits for the stage builds that hold it.
	*
	* Until then the frame runs the older registration with its own passes and commit. So a commit captures what its registration was
	* made with, and reads shared state only for the frame's values. `active` is asked of the newest registration.
	*
	* a_adopted runs once per registration, at the Begin from which the frame uses it. Use it to switch in what the frame binds outside
	* the graph. It needs a key made of variables only: another key may never match the adopted values.
	*/
	template <class Key, class State = void>
	DeclaredClientOf<State> DeclareClient(std::string a_id, Dependencies a_dependencies, std::function<std::optional<Key>(const Inputs&)> a_key,
		typename Detail::ClientCalls<Key, State>::Make a_make, typename Detail::ClientCalls<Key, State>::Adopted a_adopted = {})
	{
		Detail::ClientFunctions functions;
		functions.key = [key = std::move(a_key)](const Inputs& a_inputs) -> Detail::ErasedKey {
			auto value = key(a_inputs);
			if (!value)
				return nullptr;
			return std::make_shared<const Key>(std::move(*value));
		};
		functions.equal = [](const void* a_left, const void* a_right) { return *static_cast<const Key*>(a_left) == *static_cast<const Key*>(a_right); };
		if constexpr (std::is_void_v<State>) {
			functions.make = [make = std::move(a_make)](const void* a_keyValue, FrameAnchors::ClientDesc& a_out, Detail::ErasedState&) { return make(*static_cast<const Key*>(a_keyValue), a_out); };
			if (a_adopted)
				functions.adopted = [adopted = std::move(a_adopted)](const void* a_keyValue, const Detail::ErasedState&) { adopted(*static_cast<const Key*>(a_keyValue)); };
		} else {
			functions.make = [make = std::move(a_make)](const void* a_keyValue, FrameAnchors::ClientDesc& a_out, Detail::ErasedState& a_state) {
				a_state = make(*static_cast<const Key*>(a_keyValue), a_out);
				return a_state != nullptr;
			};
			if (a_adopted)
				functions.adopted = [adopted = std::move(a_adopted)](const void* a_keyValue, const Detail::ErasedState& a_state) {
					adopted(*static_cast<const Key*>(a_keyValue), *Detail::StateOf<State>(a_state));
				};
		}
		return DeclaredClientOf<State>(Detail::DeclareClient(std::move(a_id), std::move(a_dependencies), std::move(functions)));
	}

	/** @brief A client that registers once and never changes. */
	inline DeclaredClientOf<void> DeclareClient(std::string a_id, std::function<bool(FrameAnchors::ClientDesc&)> a_make)
	{
		return DeclareClient<std::monostate>(
			std::move(a_id), {}, [](const Inputs&) { return std::optional<std::monostate>(std::in_place); },
			[make = std::move(a_make)](const std::monostate&, FrameAnchors::ClientDesc& a_client) { return make(a_client); });
	}

	/** @brief A client whose state is the key its registration was made from. a_make returns false when it cannot be made (fatal). */
	template <class Key>
	DeclaredClientOf<const Key> DeclareKeyedClient(std::string a_id, Dependencies a_dependencies, std::function<std::optional<Key>(const Inputs&)> a_key,
		std::function<bool(const Key&, FrameAnchors::ClientDesc&)> a_make)
	{
		return DeclareClient<Key, const Key>(std::move(a_id), std::move(a_dependencies), std::move(a_key),
			[make = std::move(a_make)](const Key& a_value, FrameAnchors::ClientDesc& a_client) {
				return make(a_value, a_client) ? std::make_shared<const Key>(a_value) : nullptr;
			});
	}

	/** @brief How long a declared program keeps what it built. */
	enum class KeepPrograms : std::uint8_t
	{
		Session,  // a value that comes back finds its program
		Used,     // only what the adopted revision and newer ones use
	};

	namespace Detail
	{
		struct ProgramDeclaration;
		using ErasedProgram = std::shared_ptr<const void>;
		struct ProgramFunctions
		{
			std::function<ErasedKey(const Inputs&)> key;
			std::function<bool(const void*, const void*)> equal;
			std::function<ErasedProgram(const void*)> build;  // any thread. Null is a failed build
		};
		std::shared_ptr<ProgramDeclaration> DeclareProgram(std::string a_name, Dependencies a_dependencies, ProgramFunctions a_functions, KeepPrograms a_keep);
		ErasedProgram ProgramFor(const ProgramDeclaration* a_program, const Inputs& a_values);
		ErasedProgram AdoptedProgram(const ProgramDeclaration* a_program);
	}

	/** @brief Keep it for as long as the feature uses the program. */
	template <class P>
	class DeclaredProgram
	{
	public:
		DeclaredProgram() = default;
		explicit DeclaredProgram(std::shared_ptr<Detail::ProgramDeclaration> a_declaration) :
			declaration(std::move(a_declaration)) {}

		/** @brief Render thread. The program for a revision's values, for a client's key or make function or a texture's description. */
		std::shared_ptr<const P> For(const Inputs& a_values) const
		{
			return std::static_pointer_cast<const P>(Detail::ProgramFor(declaration.get(), a_values));
		}

		const std::shared_ptr<Detail::ProgramDeclaration>& Declaration() const { return declaration; }

		explicit operator bool() const { return declaration != nullptr; }

	private:
		std::shared_ptr<Detail::ProgramDeclaration> declaration;
	};

	/**
	* @brief Render owner, at setup. For clients that learn which programs they need only while they are made (ProgramSet::Want). While
	* a_ready is false the revision does not start; it runs again when the wanted programs are built. Without this the client's old
	* registration could draw into textures that the revision takes away.
	*/
	void DeclareStartCheck(std::string_view a_name, const Dependencies& a_dependencies, std::function<bool(const Inputs&)> a_ready);

	/**
	* @brief Render owner, at setup. A program as a function of a_dependencies: a_key gives what it is built from (defines, a sample
	* count), and a_build builds it on the programs lane (ProgramService.h). A revision waits for its programs, so a compile never
	* blocks a Begin. A failed build is fatal.
	*
	* a_key runs only when a dependency changed, so it reads state outside CS through an Observed (Frame/Observed.h) it depends on.
	*/
	template <class KeyFn, class BuildFn>
	auto DeclareProgram(std::string a_name, Dependencies a_dependencies, KeyFn a_key, BuildFn a_build, KeepPrograms a_keep = KeepPrograms::Session)
	{
		using Key = std::decay_t<std::invoke_result_t<KeyFn&, const Inputs&>>;
		using Built = std::decay_t<std::invoke_result_t<BuildFn&, const Key&>>;
		using ProgramType = std::remove_const_t<typename Built::element_type>;
		Detail::ProgramFunctions functions;
		functions.key = [key = std::move(a_key)](const Inputs& a_inputs) mutable -> Detail::ErasedKey { return std::make_shared<const Key>(key(a_inputs)); };
		functions.equal = [](const void* a_left, const void* a_right) { return *static_cast<const Key*>(a_left) == *static_cast<const Key*>(a_right); };
		functions.build = [build = std::move(a_build)](const void* a_keyValue) mutable -> Detail::ErasedProgram {
			std::shared_ptr<const ProgramType> program = build(*static_cast<const Key*>(a_keyValue));
			return program;
		};
		return DeclaredProgram<ProgramType>(Detail::DeclareProgram(std::move(a_name), std::move(a_dependencies), std::move(functions), a_keep));
	}

	namespace Detail
	{
		/** @brief Fatal when a_index names no variable, which is a setting that is not bound. */
		void RequireBound(std::uint32_t a_index, std::string_view a_reader);
	}

	/**
	* @brief At setup. A frame variable computed from one bound setting. It fires only when the result changes, so a declaration on it
	* ignores edits that keep the result. Declaring a name again returns the first variable.
	*/
	template <class T>
	Vars::Var<std::uint32_t> DeriveFromSetting(std::string_view a_name, const CS::Setting<T>& a_setting, std::function<std::uint32_t(const T&)> a_fn)
	{
		auto name = "Derived." + std::string(a_name);
		auto& store = Vars::Store();
		if (const auto known = store.Find(name); known != org::services::kNoVariable)
			return { known };
		Detail::RequireBound(a_setting.Id(), name);
		const Vars::Var<CS::SettingValue> setting{ a_setting.Id() };
		return store.Derive<std::uint32_t>(std::move(name), { setting.index },
			[setting, fn = std::move(a_fn)](const org::services::VariableSnapshot& a_values) { return fn(a_values.Get(setting).As<T>()); });
	}

	/** @brief What the frame reads: the adopted revision's variables, and the declared textures as they are bound. */
	class AdoptedRevision
	{
	public:
		/** @brief Null before the first revision that built it is adopted. */
		template <class P>
		std::shared_ptr<const P> Program(const DeclaredProgram<P>& a_program) const
		{
			return std::static_pointer_cast<const P>(Detail::AdoptedProgram(a_program.Declaration().get()));
		}

		template <class T>
		T Get(Vars::Var<T> a_variable) const
		{
			return Values().Get(a_variable);
		}

		template <class T>
		T Get(const CS::Setting<T>& a_setting) const
		{
			return Values().Get(a_setting);
		}

		/** @brief The bound version's width, height, and depth (3D) or slice count (2D). A buffer's width is its element count. */
		template <class Twin>
		std::array<std::uint32_t, 3> Extent(const DeclaredTwin<Twin>& a_resource) const
		{
			return ExtentOf(a_resource.Declaration().get());
		}

		/** @brief The bound version, for a commit to hand to NoteWritten from its executed callback. */
		template <class Twin>
		const void* Version(const DeclaredTwin<Twin>& a_resource) const
		{
			return VersionOf(a_resource.Declaration().get());
		}

		/** @brief Whether a submitted run wrote the bound version (NoteWritten). If not, it holds only its birth. */
		template <class Twin>
		bool Written(const DeclaredTwin<Twin>& a_resource) const
		{
			return WrittenOf(a_resource.Declaration().get());
		}

		/** @brief For a function that also reads a revision being made. The newest written values before the first adoption. */
		Inputs Values() const;

	private:
		std::array<std::uint32_t, 3> ExtentOf(const Detail::ResourceDeclaration* a_resource) const;
		const void* VersionOf(const Detail::ResourceDeclaration* a_resource) const;
		bool WrittenOf(const Detail::ResourceDeclaration* a_resource) const;
	};

	namespace Detail
	{
		void NoteWritten(ResourceDeclaration* a_resource, const void* a_version);
	}

	/** @brief Render thread, in a client's executed callback: the submitted run wrote a_version. Ignored when that is no longer bound. */
	template <class Twin>
	void NoteWritten(const DeclaredTwin<Twin>& a_resource, const void* a_version)
	{
		Detail::NoteWritten(a_resource.Declaration().get(), a_version);
	}
}

namespace RenderGraph::Frame::Revision
{
	/** @brief Render thread. */
	const Frame::AdoptedRevision& Adopted();
}
