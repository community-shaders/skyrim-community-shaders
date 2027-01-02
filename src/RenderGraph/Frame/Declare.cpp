#include "RenderGraph/Frame/Declare.h"

#include "Render/Runtime/LateRecordingThread.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/DeclareLane.h"
#include "RenderGraph/Frame/DeclareRegistration.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/VariablesLane.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameClock.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include <ORGModuleServices/Async/SerializedTaskPump.h>
#include <ORGModuleServices/Variables.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <utility>

namespace RenderGraph::Frame
{
	namespace
	{
		template <class... Args>
		[[noreturn]] void Refuse(fmt::format_string<Args...> a_format, Args&&... a_args)
		{
			RenderGraph::Fatal("frame declaration", fmt::format(a_format, std::forward<Args>(a_args)...));
		}

		/** @brief Declarations are made and evaluated on the thread that owns rendering, so the registry has no lock. */
		void RequireRenderOwner(std::string_view a_what)
		{
			if (!FrameAnchors::IsRenderOwner())
				Refuse("{} ran on thread {}, which does not own rendering; declarations are made and evaluated there only",
					a_what, ::GetCurrentThreadId());
		}

		struct DependencyState
		{
			std::vector<std::uint32_t> indices;
			std::vector<std::uint64_t> serials;  // at the last evaluation, 0 before the first

			void Resolve(const Dependencies& a_dependencies, std::string_view a_owner)
			{
				for (const auto& dependency : a_dependencies) {
					Detail::RequireBound(dependency.variable, a_owner);
					indices.push_back(dependency.variable);
				}
				serials.assign(indices.size(), 0);
			}

			/** @brief Whether a_values changed a dependency since the last call. */
			bool Changed(const org::services::VariableSnapshot& a_values)
			{
				bool changed = false;
				for (std::size_t i = 0; i < indices.size(); ++i) {
					// A variable declared after the snapshot was taken comes with the next one.
					if (indices[i] >= a_values.Size()) {
						changed |= serials[i] == 0;
						continue;
					}
					const auto serial = a_values.Serial(indices[i]);
					changed |= serial != serials[i];
					serials[i] = serial;
				}
				return changed;
			}

			/** @brief Zero for a variable that is not in a_values yet. */
			std::vector<std::uint64_t> SerialsIn(const org::services::VariableSnapshot& a_values) const
			{
				std::vector<std::uint64_t> out(indices.size(), 0);
				for (std::size_t i = 0; i < indices.size(); ++i)
					if (indices[i] < a_values.Size())
						out[i] = a_values.Serial(indices[i]);
				return out;
			}

			/** @brief For the declaration a_owner's functions, which may read only these dependencies. */
			Inputs ValuesOf(const org::services::VariableSnapshot* a_snapshot, std::string_view a_owner) const { return Inputs(a_snapshot, indices, a_owner); }
		};

		using DeclaredExtent = std::array<unsigned int, 3>;

		/** @brief Fatal when a size depends on a variable that holds constants only, such as the shader generation. */
		void RequireSizes(const DependencyState& a_state, std::string_view a_owner)
		{
			try {
				org::services::RequireSizes(Vars::Store(), a_state.indices, a_owner);
			} catch (const std::invalid_argument& a_error) {
				Refuse("{}; size it by a sizing variable such as RenderSize or DisplaySize", a_error.what());
			}
		}
	}

	namespace Detail
	{
		/** @brief A texture's or a buffer's. A buffer's extent is its element count, one high and deep. */
		struct ResourceDeclaration
		{
			std::string name;
			DependencyState dependencies;
			std::function<DeclaredExtent(const Inputs&)> extent;  // fatal when anything else of the description changed
			RenewFn renew;
			std::shared_ptr<GraphResources::Resource> twin;
			DeclaredExtent asked{};     // the extent of the last version asked for
			std::uint64_t renewed = 0;  // the renew count of the last version asked for
			// The first version is made again on the lane, so it is born as declared.
			bool bornPending = false;
			// The version a submitted run wrote (NoteWritten). Weak, since a later version may be made at a freed one's address.
			std::weak_ptr<const void> writtenVersion;
		};

		struct ClientDeclaration
		{
			std::string id;
			DependencyState dependencies;
			ClientFunctions functions;
			ErasedKey key;  // the registered client's, null while none is registered
			bool registered = false;
			bool invalid = true;                 // a new declaration, evaluated at the next revision
			bool adoptPending = false;           // the registration's adopted call has not run yet, or its removal is not adopted
			std::uint64_t registeredSerial = 0;  // the change serial of the values the registration, or its removal, was made for
			std::uint64_t generation = 0;        // the newest registration's
			ErasedState state;                   // the newest registration's, null for a client without one
			ErasedState adoptedState;            // the adopted registration's. A removed one's until the removal is adopted
		};

		struct ProgramBuild
		{
			ErasedKey key;
			std::shared_ptr<org::services::ProgramSlot> slot;
		};

		/** @brief A key and the dependencies' serials it was given for. */
		struct ProgramKeyAt
		{
			std::vector<std::uint64_t> serials;
			ErasedKey key;
		};

		struct ProgramDeclaration
		{
			std::string name;
			DependencyState dependencies;
			ProgramFunctions functions;
			KeepPrograms keep = KeepPrograms::Session;
			// Render thread only.
			std::vector<std::pair<ErasedKey, ErasedProgram>> built;
			std::vector<ProgramBuild> building;
			ErasedKey wanted;     // the key of the newest values checked
			bool invalid = true;  // a new declaration, evaluated at the next revision start
			std::deque<ProgramKeyAt> keys;
			// Kept apart: frames keep the adopted revision while a build runs, and the key function reads state outside the values, so asking
			// it again could give a key that is not built.
			std::optional<ProgramKeyAt> adoptedKey;
			ErasedProgram adopted;
			std::shared_ptr<const void> adoptedValues;  // the snapshot of adopted
		};
	}

	namespace
	{
		struct DeclarationRegistry
		{
			// Render thread only.
			std::vector<std::weak_ptr<Detail::ResourceDeclaration>> resources;
			std::vector<std::weak_ptr<Detail::ClientDeclaration>> clients;
			std::vector<std::weak_ptr<Detail::ProgramDeclaration>> programs;
			struct StartCheck
			{
				std::string name;
				DependencyState dependencies;
				std::function<bool(const Inputs&)> ready;
				bool passed = false;  // for the newest values
			};
			std::vector<StartCheck> startChecks;
			bool dirty = false;
			// The change serial and count of the values the last Evaluate saw.
			std::optional<std::pair<std::uint64_t, std::size_t>> evaluated;
		};

		// The revision being prepared needs only the newest.
		constexpr std::size_t kRememberedKeys = 8;

		void RememberKey(Detail::ProgramDeclaration& a_program, const org::services::VariableSnapshot& a_values, Detail::ErasedKey a_key)
		{
			a_program.keys.push_back({ a_program.dependencies.SerialsIn(a_values), std::move(a_key) });
			while (a_program.keys.size() > kRememberedKeys)
				a_program.keys.pop_front();
		}

		/** @brief The newest key given for the same serials. Asks the key function only for values no revision start evaluated. */
		Detail::ErasedKey KeyAt(const Detail::ProgramDeclaration& a_program, const Inputs& a_values)
		{
			if (const auto* values = a_values.Snapshot()) {
				const auto serials = a_program.dependencies.SerialsIn(*values);
				for (auto it = a_program.keys.rbegin(); it != a_program.keys.rend(); ++it)
					if (it->serials == serials)
						return it->key;
				if (a_program.adoptedKey && a_program.adoptedKey->serials == serials)
					return a_program.adoptedKey->key;
			}
			return a_program.functions.key(a_program.dependencies.ValuesOf(a_values.Snapshot(), a_program.name));
		}

		/** @brief Null when a_key is not built. */
		const Detail::ErasedProgram* FindProgram(const Detail::ProgramDeclaration& a_program, const Detail::ErasedKey& a_key)
		{
			for (const auto& [key, program] : a_program.built)
				if (a_program.functions.equal(key.get(), a_key.get()))
					return &program;
			return nullptr;
		}

		/** @brief Forgets the keys from before the adopted one and, unless they are kept for the session, the programs that no remaining key names. */
		void DropUnused(Detail::ProgramDeclaration& a_program)
		{
			const auto adopted = std::ranges::find(a_program.keys, a_program.adoptedKey->serials, &Detail::ProgramKeyAt::serials);
			if (adopted != a_program.keys.end())
				a_program.keys.erase(a_program.keys.begin(), adopted);
			if (a_program.keep == KeepPrograms::Session)
				return;
			std::erase_if(a_program.built, [&](const auto& a_built) {
				const auto same = [&](const Detail::ErasedKey& a_key) { return a_key && a_program.functions.equal(a_key.get(), a_built.first.get()); };
				return !same(a_program.wanted) && !same(a_program.adoptedKey->key) && std::ranges::none_of(a_program.keys, same, &Detail::ProgramKeyAt::key);
			});
		}

		/** @brief Takes the builds Programs::Collect collected, which is fatal there when one failed. */
		void CollectProgramBuilds(Detail::ProgramDeclaration& a_program)
		{
			std::erase_if(a_program.building, [&](const Detail::ProgramBuild& a_build) {
				if (!a_build.slot->collected)
					return false;
				a_program.built.emplace_back(a_build.key, a_build.slot->program);
				logger::info("[ORG] frame declaration: program {} built on the programs queue ({} kept)", a_program.name, a_program.built.size());
				return true;
			});
		}

		/** @brief The build gates the next revision start. */
		void StartProgramBuild(Detail::ProgramDeclaration& a_program, const Detail::ErasedKey& a_key)
		{
			for (const auto& running : a_program.building)
				if (a_program.functions.equal(running.key.get(), a_key.get()))
					return;
			logger::info("[ORG] frame declaration: program {} is built for new values; the next revision starts once it is", a_program.name);
			auto slot = Programs::Service().Queue(a_program.name, [key = a_key, build = a_program.functions.build]() -> std::shared_ptr<const void> {
				ZoneScopedN("CS.Frame.Program.Build");
				return build(key.get()); }, true);
			a_program.building.push_back({ a_key, std::move(slot) });
		}

		DeclarationRegistry& DeclarationsOf()
		{
			static DeclarationRegistry s_registry;
			return s_registry;
		}

		template <class Desc>
		DeclaredExtent ExtentOfDesc(const Desc& a_desc)
		{
			if constexpr (std::is_same_v<Desc, D3D11_TEXTURE3D_DESC>)
				return { a_desc.Width, a_desc.Height, a_desc.Depth };
			else
				return { a_desc.Width, a_desc.Height, a_desc.ArraySize };
		}

		template <class Desc>
		Desc WithExtent(Desc a_desc, const DeclaredExtent& a_extent)
		{
			a_desc.Width = a_extent[0];
			a_desc.Height = a_extent[1];
			if constexpr (std::is_same_v<Desc, D3D11_TEXTURE3D_DESC>)
				a_desc.Depth = a_extent[2];
			else
				a_desc.ArraySize = a_extent[2];
			return a_desc;
		}

		/** @brief a_desc's extent. Fatal when a_desc differs from a_base in anything else. A 2D texture's slice count is part of its extent. */
		template <class Desc>
		DeclaredExtent ExtentOfSameShape(const Desc& a_desc, const Desc& a_base, std::string_view a_name)
		{
			const auto extent = ExtentOfDesc(a_desc);
			const auto expected = WithExtent(a_base, extent);
			if (std::memcmp(&a_desc, &expected, sizeof(Desc)) != 0)
				Refuse("{}'s description changed more than its extent", a_name);
			return extent;
		}

		std::shared_ptr<Detail::ResourceDeclaration> NewDeclaration(const std::string& a_name, const Dependencies& a_dependencies, bool a_described)
		{
			RequireRenderOwner(fmt::format("the declaration of {}", a_name));
			if (!a_described)
				Refuse("{} has no description", a_name);
			auto declaration = std::make_shared<Detail::ResourceDeclaration>();
			declaration->name = a_name;
			declaration->dependencies.Resolve(a_dependencies, a_name);
			RequireSizes(declaration->dependencies, a_name);
			return declaration;
		}

		template <class Twin>
		DeclaredTwin<Twin> Declared(std::shared_ptr<Detail::ResourceDeclaration> a_declaration, std::shared_ptr<Twin> a_twin)
		{
			a_declaration->asked = a_twin->CurrentExtent();
			a_declaration->bornPending = a_twin->BirthOf().Writes();
			auto* typed = a_twin.get();
			a_declaration->twin = std::move(a_twin);
			auto& registry = DeclarationsOf();
			registry.resources.push_back(a_declaration);
			registry.dirty = true;
			return { std::move(a_declaration), typed };
		}

		template <class Twin, class DescFn>
		DeclaredTwin<Twin> DeclareTexture(std::string a_name, Dependencies a_dependencies, DescFn a_desc, GraphResources::Options a_options, RenewFn a_renew)
		{
			auto declaration = NewDeclaration(a_name, a_dependencies, static_cast<bool>(a_desc));
			// Versions are what a revision changes.
			a_options.versioned = true;
			// A Transient's memory may be shared within a frame, so its first writer of each frame fills it, and no birth may.
			if (a_options.lifetime == GraphResources::Lifetime::Transient && a_options.birth.Writes())
				Refuse("{} is declared Transient with a birth that writes it; a Transient texture is born undefined, so declare it Persistent or History",
					a_name);
			const auto newest = declaration->dependencies.ValuesOf(nullptr, declaration->name);
			const auto desc = a_desc(newest);
			auto twin = std::make_shared<Twin>(desc, a_name, a_options);
			if (!*twin)
				Refuse("{} could not be made", a_name);
			if (const auto why = twin->WhyUnborn())
				Refuse("{} cannot be born as declared: {}", a_name, *why);
			if (a_renew)
				declaration->renewed = a_renew(newest);
			declaration->renew = std::move(a_renew);
			declaration->extent = [name = a_name, desc, next = std::move(a_desc)](const Inputs& a_inputs) { return ExtentOfSameShape(next(a_inputs), desc, name); };
			return Declared(std::move(declaration), std::move(twin));
		}

		/** @brief The description's element count, as an extent. Fatal when a_desc differs from a_base in more than its size. */
		DeclaredExtent BufferExtent(const D3D11_BUFFER_DESC& a_desc, const D3D11_BUFFER_DESC& a_base, std::string_view a_name)
		{
			auto shape = a_desc;
			shape.ByteWidth = a_base.ByteWidth;
			if (std::memcmp(&shape, &a_base, sizeof(D3D11_BUFFER_DESC)) != 0)
				Refuse("{}'s description changed more than its size", a_name);
			if (!a_desc.ByteWidth || a_desc.ByteWidth % a_desc.StructureByteStride != 0)
				Refuse("{}'s size, {} bytes, is no whole number of {}-byte elements", a_name, a_desc.ByteWidth, a_desc.StructureByteStride);
			return { a_desc.ByteWidth / a_desc.StructureByteStride, 1, 1 };
		}

		/** @brief One texel at the last mip. */
		std::uint32_t DeclaredSmallestExtent(std::uint32_t a_mips)
		{
			return 1u << ((std::max)(a_mips, 1u) - 1u);
		}

		/** @brief a_desc, or the smallest extent while a_exists says the texture does not exist. */
		template <class Desc, class DescFn>
		std::function<Desc(const Inputs&)> ExistingDesc(std::string_view a_name, DescFn a_desc, Existence a_exists)
		{
			if (!a_exists.on)
				return a_desc;
			return [name = std::string(a_name), desc = std::move(a_desc), on = std::move(a_exists.on)](const Inputs& a_inputs) {
				auto out = desc(a_inputs);
				if (!out.MipLevels)
					Refuse("{} has an existence rule and the whole mip chain; give it a fixed mip count", name);
				if (on(a_inputs))
					return out;
				const auto smallest = DeclaredSmallestExtent(out.MipLevels);
				out.Width = smallest;
				out.Height = smallest;
				if constexpr (std::is_same_v<Desc, D3D11_TEXTURE3D_DESC>)
					out.Depth = smallest;
				return out;
			};
		}

		Dependencies WithExistence(Dependencies a_dependencies, const Existence& a_exists)
		{
			for (const auto& dependency : a_exists.dependencies)
				a_dependencies.push_back(dependency);
			return a_dependencies;
		}

		/** @brief Registers, registers again or retires a client for a new key. Null when nothing changed. */
		std::optional<FrameAnchors::StageBuildNeed> EvaluateClient(Detail::ClientDeclaration& a_client, const Inputs& a_values)
		{
			auto key = a_client.functions.key(a_values);
			if (!key && !a_client.registered)
				return std::nullopt;
			if (key && a_client.registered && a_client.functions.equal(key.get(), a_client.key.get()))
				return std::nullopt;
			// A retired registration's too, while a build holds it.
			const auto before = FrameAnchors::ClientSegments(a_client.id);
			const auto* values = a_values.Snapshot();
			a_client.registeredSerial = values ? values->Serial() : 0;
			if (!key) {
				// The frame runs the old registration, with its state, until the revision without it is adopted, as with a new key.
				FrameAnchors::Retire(a_client.id);
				a_client.registered = false;
				a_client.adoptPending = true;
				a_client.key.reset();
				a_client.state.reset();
				logger::info("[ORG] frame declaration: client {} removed for the next revision", a_client.id);
				return FrameAnchors::StageBuildNeed{ before, FrameAnchors::ClientsSerial(), fmt::format("the removal of client '{}'", a_client.id) };
			}
			FrameAnchors::ClientDesc desc{};
			Detail::ErasedState state;
			if (!a_client.functions.make(key.get(), desc, state))
				Refuse("client {} could not be made for its new key", a_client.id);
			desc.id = a_client.id;
			// A schedule that still holds the old registration keeps running it, with its state, until the new build is in.
			desc.generation = ++a_client.generation;
			desc.state = state;
			a_client.state = std::move(state);
			if (!FrameAnchors::Register(std::move(desc)))
				Refuse("client {} was refused by the frame anchors", a_client.id);
			a_client.registered = true;
			a_client.adoptPending = a_client.functions.adopted || a_client.state;
			a_client.key = std::move(key);
			logger::info("[ORG] frame declaration: client {} registered for the next revision", a_client.id);
			return FrameAnchors::StageBuildNeed{ before | FrameAnchors::ClientSegments(a_client.id), FrameAnchors::ClientsSerial(),
				fmt::format("client '{}'", a_client.id) };
		}

		void AdoptRegistration(Detail::ClientDeclaration& a_client)
		{
			a_client.adoptPending = false;
			// The newest registration has the registered key. A removed one has no state.
			a_client.adoptedState = a_client.state;
			if (a_client.registered && a_client.functions.adopted)
				a_client.functions.adopted(a_client.key.get(), a_client.adoptedState);
		}
	}

	void Detail::RequireBound(std::uint32_t a_index, std::string_view a_reader)
	{
		if (a_index == org::services::kNoVariable)
			Refuse("{} depends on a setting that is not bound (CS::Setting::Bind)", a_reader);
	}

	void Inputs::CheckRead(std::uint32_t a_index) const
	{
		Detail::RequireBound(a_index, declared ? reader : std::string_view("a read of a revision's values"));
#ifndef CS_RELEASE_PROFILE
		if (!declared || std::ranges::contains(*declared, a_index))
			return;
		// Render owner only.
		static std::set<std::pair<std::string, std::uint32_t>> s_logged;
		if (s_logged.emplace(reader, a_index).second)
			logger::error("[ORG] frame declaration: {} reads {}, which it does not declare: a change of it leaves the old result in place", reader,
				Vars::Store().Name(a_index));
#endif
	}

	DeclaredTexture2D DeclareTexture2D(std::string a_name, Dependencies a_dependencies, Texture2DDescFn a_desc, const GraphResources::Options& a_options,
		RenewFn a_renew)
	{
		return DeclareTexture<GraphResources::Texture2D>(std::move(a_name), std::move(a_dependencies), std::move(a_desc), a_options, std::move(a_renew));
	}

	DeclaredTexture3D DeclareTexture3D(std::string a_name, Dependencies a_dependencies, Texture3DDescFn a_desc, const GraphResources::Options& a_options,
		RenewFn a_renew)
	{
		return DeclareTexture<GraphResources::Texture3D>(std::move(a_name), std::move(a_dependencies), std::move(a_desc), a_options, std::move(a_renew));
	}

	DeclaredTexture2D DeclareTexture2D(std::string a_name, Dependencies a_dependencies, Texture2DDescFn a_desc, const GraphResources::Options& a_options,
		Existence a_exists)
	{
		auto dependencies = WithExistence(std::move(a_dependencies), a_exists);
		auto desc = ExistingDesc<D3D11_TEXTURE2D_DESC>(a_name, std::move(a_desc), std::move(a_exists));
		return DeclareTexture<GraphResources::Texture2D>(std::move(a_name), std::move(dependencies), std::move(desc), a_options, {});
	}

	DeclaredTexture3D DeclareTexture3D(std::string a_name, Dependencies a_dependencies, Texture3DDescFn a_desc, const GraphResources::Options& a_options,
		Existence a_exists)
	{
		auto dependencies = WithExistence(std::move(a_dependencies), a_exists);
		auto desc = ExistingDesc<D3D11_TEXTURE3D_DESC>(a_name, std::move(a_desc), std::move(a_exists));
		return DeclareTexture<GraphResources::Texture3D>(std::move(a_name), std::move(dependencies), std::move(desc), a_options, {});
	}

	DeclaredTexture2D DeclareTexture2D(std::string a_name, SizedDesc2D a_desc, const GraphResources::Options& a_options, Existence a_exists)
	{
		return DeclareTexture2D(std::move(a_name), std::move(a_desc.dependencies), std::move(a_desc.desc), a_options, std::move(a_exists));
	}

	namespace
	{
		SizedDesc2D SizedBy(Vars::Var<Vars::Extent2D> a_size, D3D11_TEXTURE2D_DESC a_desc, std::uint32_t a_divisor)
		{
			const auto divisor = (std::max)(a_divisor, 1u);
			return { DependsOn(a_size), [a_size, a_desc, divisor](const Inputs& a_inputs) {
						const auto size = a_inputs.Get(a_size);
						if (!size.width || !size.height)
							Refuse("{} is zero; the engine target set writes the display size before the first declaration", Vars::Store().Name(a_size.index));
						auto desc = a_desc;
						desc.Width = (size.width + divisor - 1) / divisor;
						desc.Height = (size.height + divisor - 1) / divisor;
						return desc;
					} };
		}
	}

	SizedDesc2D DisplaySized(D3D11_TEXTURE2D_DESC a_desc, std::uint32_t a_divisor)
	{
		return SizedBy(Vars::DisplaySize(), a_desc, a_divisor);
	}

	SizedDesc2D RenderSized(D3D11_TEXTURE2D_DESC a_desc, std::uint32_t a_divisor)
	{
		return SizedBy(Vars::RenderSize(), a_desc, a_divisor);
	}

	DeclaredBuffer DeclareBuffer(std::string a_name, Dependencies a_dependencies, BufferDescFn a_desc, const GraphResources::Options& a_options)
	{
		auto declaration = NewDeclaration(a_name, a_dependencies, static_cast<bool>(a_desc));
		const auto desc = a_desc(declaration->dependencies.ValuesOf(nullptr, declaration->name));
		if (!(desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) || !desc.StructureByteStride)
			Refuse("{} is no structured buffer", a_name);
		auto options = a_options;
		options.versioned = true;
		auto twin = std::make_shared<GraphResources::StructuredBuffer>(desc, BufferExtent(desc, desc, a_name)[0], a_name, options);
		if (!*twin)
			Refuse("{} could not be made", a_name);
		if (!twin->BufferVersions())
			Refuse("{} has no versions: a declared buffer is not a transient", a_name);
		if (a_options.birth.GetKind() == Birth::Kind::Value)
			Refuse("{} is a buffer born with a value; a buffer is born Zero or Undefined", a_name);
		declaration->extent = [name = a_name, desc, next = std::move(a_desc)](const Inputs& a_inputs) { return BufferExtent(next(a_inputs), desc, name); };
		return Declared(std::move(declaration), std::move(twin));
	}

	bool DeclaredClient::Registered() const
	{
		return declaration && declaration->registered;
	}

	bool DeclaredClient::MayRun() const
	{
		return declaration && (declaration->registered || declaration->adoptPending);
	}

	FrameAnchors::Placement Detail::PlacementOf(const ClientDeclaration* a_client, FrameAnchors::Anchor a_anchor)
	{
		if (!a_client)
			return { .reason = FrameAnchors::Reason::Unregistered };
		return FrameAnchors::Place(a_client->id, a_anchor);
	}

	Detail::ErasedState Detail::AdoptedOf(const ClientDeclaration* a_client)
	{
		return a_client ? a_client->adoptedState : nullptr;
	}

	void DeclareStartCheck(std::string_view a_name, const Dependencies& a_dependencies, std::function<bool(const Inputs&)> a_ready)
	{
		RequireRenderOwner(fmt::format("the start check of {}", a_name));
		DeclarationRegistry::StartCheck check{ .name = std::string(a_name), .ready = std::move(a_ready) };
		check.dependencies.Resolve(a_dependencies, a_name);
		DeclarationsOf().startChecks.push_back(std::move(check));
	}

	DeclaredClient Detail::DeclareClient(std::string a_id, Dependencies a_dependencies, ClientFunctions a_functions)
	{
		RequireRenderOwner(fmt::format("the declaration of client {}", a_id));
		if (!a_functions.key || !a_functions.equal || !a_functions.make)
			Refuse("client {} has no key or make function", a_id);
		auto declaration = std::make_shared<ClientDeclaration>();
		declaration->id = std::move(a_id);
		declaration->dependencies.Resolve(a_dependencies, declaration->id);
		declaration->functions = std::move(a_functions);
		auto& registry = DeclarationsOf();
		registry.clients.push_back(declaration);
		registry.dirty = true;
		return DeclaredClient(std::move(declaration));
	}

	std::shared_ptr<Detail::ProgramDeclaration> Detail::DeclareProgram(std::string a_name, Dependencies a_dependencies, ProgramFunctions a_functions,
		KeepPrograms a_keep)
	{
		RequireRenderOwner(fmt::format("the declaration of program {}", a_name));
		if (!a_functions.key || !a_functions.equal || !a_functions.build)
			Refuse("program {} has no key or build function", a_name);
		auto declaration = std::make_shared<ProgramDeclaration>();
		declaration->name = std::move(a_name);
		declaration->dependencies.Resolve(a_dependencies, declaration->name);
		declaration->functions = std::move(a_functions);
		declaration->keep = a_keep;
		// The next revision start evaluates the key and queues the build.
		auto& registry = DeclarationsOf();
		registry.programs.push_back(declaration);
		registry.dirty = true;
		return declaration;
	}

	Detail::ErasedProgram Detail::ProgramFor(const ProgramDeclaration* a_program, const Inputs& a_values)
	{
		if (!a_program)
			return nullptr;
		const auto key = KeyAt(*a_program, a_values);
		if (const auto* found = FindProgram(*a_program, key))
			return *found;
		Refuse("program {} has no build for this revision's values", a_program->name);
	}

	Detail::ErasedProgram Detail::AdoptedProgram(const ProgramDeclaration* a_program)
	{
		return a_program ? a_program->adopted : nullptr;
	}

	Inputs AdoptedRevision::Values() const
	{
		return Inputs(Vars::Lane::Adopted().get());
	}

	std::array<std::uint32_t, 3> AdoptedRevision::ExtentOf(const Detail::ResourceDeclaration* a_resource) const
	{
		return a_resource ? a_resource->twin->CurrentExtent() : std::array<std::uint32_t, 3>{};
	}

	const void* AdoptedRevision::VersionOf(const Detail::ResourceDeclaration* a_resource) const
	{
		return a_resource ? a_resource->twin->Graph().get() : nullptr;
	}

	bool AdoptedRevision::WrittenOf(const Detail::ResourceDeclaration* a_resource) const
	{
		const void* version = VersionOf(a_resource);
		return version && a_resource->writtenVersion.lock().get() == version;
	}

	void Detail::NoteWritten(ResourceDeclaration* a_resource, const void* a_version)
	{
		if (a_resource && a_version && a_resource->twin->Graph().get() == a_version)
			a_resource->writtenVersion = a_resource->twin->Graph();
	}

	namespace Declarations
	{
		std::vector<FrameAnchors::StageBuildNeed> Evaluate(const org::services::VariableSnapshot& a_values, const ExtentFn& a_extents)
		{
			RequireRenderOwner("the evaluation of the declarations");
			auto& registry = DeclarationsOf();
			// Revisions start this every frame. The same values and declarations change nothing.
			const std::pair<std::uint64_t, std::size_t> values{ a_values.Serial(), a_values.Size() };
			if (!registry.dirty && registry.evaluated == values)
				return {};
			registry.evaluated = values;
			registry.dirty = false;
			std::erase_if(registry.resources, [](const auto& a_weak) { return a_weak.expired(); });
			for (const auto& weak : registry.resources) {
				const auto resource = weak.lock();
				const bool changed = resource->dependencies.Changed(a_values);
				const bool born = std::exchange(resource->bornPending, false);
				if (!changed && !born)
					continue;
				const auto inputs = resource->dependencies.ValuesOf(&a_values, resource->name);
				const auto extent = resource->extent(inputs);
				const auto renewed = resource->renew ? resource->renew(inputs) : resource->renewed;
				const bool renew = renewed != resource->renewed || born;
				if (extent == resource->asked && !renew)
					continue;
				resource->asked = extent;
				resource->renewed = renewed;
				a_extents(*resource->twin, extent, renew);
			}
			std::vector<FrameAnchors::StageBuildNeed> needs;
			std::erase_if(registry.clients, [](const auto& a_weak) { return a_weak.expired(); });
			for (const auto& weak : registry.clients) {
				const auto client = weak.lock();
				const bool changed = client->dependencies.Changed(a_values);
				if (!changed && !client->invalid)
					continue;
				client->invalid = false;
				if (auto need = EvaluateClient(*client, client->dependencies.ValuesOf(&a_values, client->id)))
					needs.push_back(std::move(*need));
			}
			return needs;
		}

		bool ProgramsReady(const org::services::VariableSnapshot& a_values)
		{
			auto& registry = DeclarationsOf();
			std::erase_if(registry.programs, [](const auto& a_weak) { return a_weak.expired(); });
			// Fixed programs queued after setup gate too.
			bool ready = Programs::Collect();
			for (const auto& weak : registry.programs) {
				const auto program = weak.lock();
				CollectProgramBuilds(*program);
				const bool changed = program->dependencies.Changed(a_values);
				// The one place the key function runs. For() and the adoption reuse the key.
				if (changed || std::exchange(program->invalid, false)) {
					program->wanted = program->functions.key(program->dependencies.ValuesOf(&a_values, program->name));
					RememberKey(*program, a_values, program->wanted);
				}
				if (FindProgram(*program, program->wanted))
					continue;
				// A build for older values keeps running, and its program is kept like the others.
				StartProgramBuild(*program, program->wanted);
				ready = false;
			}
			return ready;
		}

		bool ClientsReady(const org::services::VariableSnapshot& a_values)
		{
			bool ready = true;
			for (auto& check : DeclarationsOf().startChecks) {
				if (check.dependencies.Changed(a_values) || !check.passed)
					check.passed = check.ready(check.dependencies.ValuesOf(&a_values, check.name));
				ready &= check.passed;
			}
			return ready;
		}

		void JoinProgramsAtSetup(const org::services::VariableSnapshot& a_values)
		{
			RequireRenderOwner("the setup build of the declared programs");
			if (ProgramsReady(a_values))
				return;
			Programs::JoinSetup("the setup build of the declared programs");
			if (!ProgramsReady(a_values))
				Refuse("a declared program has no build for the setup values after the setup wait");
		}

		std::size_t AdoptAtSetup()
		{
			RequireRenderOwner("the setup adoption of the declared clients");
			std::size_t adopted = 0;
			// Copied, since an adopted call may declare.
			const auto clients = DeclarationsOf().clients;
			for (const auto& weak : clients) {
				const auto client = weak.lock();
				if (!client || !client->adoptPending)
					continue;
				AdoptRegistration(*client);
				++adopted;
			}
			return adopted;
		}

		void NoteBegin()
		{
			auto& registry = DeclarationsOf();
			// Their builds were done before the revision that carries these values started.
			const auto& adopted = Vars::Lane::Adopted();
			if (!adopted)
				return;
			const Inputs inputs(adopted.get());
			for (const auto& weak : registry.programs)
				if (const auto program = weak.lock(); program && program->adoptedValues.get() != adopted.get()) {
					// A program declared after the adopted revision started may have no build yet. Its build changes no values, so no revision
					// follows it, and every Begin looks again until it is there.
					auto key = KeyAt(*program, inputs);
					if (const auto* found = FindProgram(*program, key)) {
						program->adoptedValues = adopted;
						program->adopted = *found;
						program->adoptedKey = Detail::ProgramKeyAt{ program->dependencies.SerialsIn(*adopted), std::move(key) };
						DropUnused(*program);
					}
				}
			// A registration is the frame's once the adopted values give its key. Only values as new as the registration's are asked: the
			// programs of older ones may never have been built for the state the key function reads now. Copied, since an adopted call may declare.
			const auto clients = registry.clients;
			for (const auto& weak : clients) {
				const auto client = weak.lock();
				if (!client || !client->adoptPending || adopted->Serial() < client->registeredSerial)
					continue;
				if (client->registered) {
					const auto key = client->functions.key(client->dependencies.ValuesOf(adopted.get(), client->id));
					if (!key || !client->functions.equal(key.get(), client->key.get()))
						continue;
				}
				AdoptRegistration(*client);
			}
		}
	}

	namespace Revision
	{
		const Frame::AdoptedRevision& Adopted()
		{
			// A pass recorded on a late recording worker reads its run instead.
			if (org::runtime::OnLateRecordingWorker()) [[unlikely]]
				org::runtime::NoteOnLateRecordingWorker("Revision::Adopted()");
			static const Frame::AdoptedRevision s_adopted;
			return s_adopted;
		}
	}
}
