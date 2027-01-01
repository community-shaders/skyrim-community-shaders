#include "RenderGraph/UndeclaredAccess.h"

#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/TapErrors.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Native/Native.h"
#include "Utils/D3D.h"

#include <Resources/Resource.h>

#include <d3d11.h>

#include <algorithm>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>

namespace RenderGraph::UndeclaredAccess
{
	namespace
	{
		thread_local const char* t_epoch = nullptr;
		thread_local bool t_declaredView = false;

		struct Subject
		{
			const char* type = "mutable D3D11 resource";
			std::string name;
			std::string detail;
		};

		enum class Outcome : std::uint8_t
		{
			Report,   // an undeclared access
			Exempt,   // immutable by its description, ORG's ownership or its creator's note, or a host feedback buffer
			Unknown,  // nothing could describe it
		};

		/** @brief ORG resources noted by their creators, weakly: a new one may get the same address. */
		struct NotedRegistry
		{
			std::mutex lock;
			std::unordered_map<const org::Resource*, std::weak_ptr<org::Resource>> resources;
			std::size_t pruneAt = 1024;
		};

		NotedRegistry& Immutables()
		{
			static NotedRegistry registry;
			return registry;
		}

		NotedRegistry& Feedbacks()
		{
			static NotedRegistry registry;
			return registry;
		}

		bool Noted(NotedRegistry& a_registry, const org::Resource* a_resource)
		{
			std::lock_guard guard(a_registry.lock);
			const auto found = a_registry.resources.find(a_resource);
			if (found == a_registry.resources.end())
				return false;
			const auto alive = found->second.lock();
			if (alive.get() == a_resource)
				return true;
			a_registry.resources.erase(found);
			return false;
		}

		void Note(NotedRegistry& a_registry, const std::shared_ptr<org::Resource>& a_resource)
		{
			if (!a_resource)
				return;
			std::lock_guard guard(a_registry.lock);
			a_registry.resources[a_resource.get()] = a_resource;
			if (a_registry.resources.size() >= a_registry.pruneAt) {
				std::erase_if(a_registry.resources, [](const auto& a_entry) { return a_entry.second.expired(); });
				a_registry.pruneAt = (std::max<std::size_t>)(1024, a_registry.resources.size() * 2);
			}
		}

		bool WrittenSince(const void* a_object)
		{
			if (!a_object)
				return false;
			Engine::Native::ResourceFacts facts;
			return Engine::Native::DescribeFacts(a_object, facts) && facts.written;
		}

		std::string SiteOf(const std::source_location& a_where)
		{
			return fmt::format("{}:{}", std::filesystem::path(a_where.file_name()).filename().string(), a_where.line());
		}

		std::string ContextOf()
		{
			if (t_epoch)
				return fmt::format("in epoch \"{}\"", t_epoch);
			if (FrameAnchors::IsRenderOwner())
				return "at capture (render thread, outside any epoch)";
			return "on another thread (scene workers, the import lane or the graph host's recording)";
		}

		std::string NameOf(ID3D11DeviceChild* a_object)
		{
			if (!a_object)
				return {};
			if (Engine::Tripwire::IsHandle(a_object))
				return Engine::Tripwire::Describe(a_object).name;
			char buffer[256]{};
			UINT size = sizeof(buffer) - 1;
			if (a_object->GetPrivateData(Util::WKPDID_D3DDebugObjectNameT, &size, buffer) == S_OK)
				return std::string(buffer, size);
			return {};
		}

		/** @brief Whether only shaders or the vertex and index stages can read it. */
		bool ShapeExempt(std::uint32_t a_bind, std::uint32_t a_dimension)
		{
			if (a_dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
				constexpr std::uint32_t geometry = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER;
				return a_bind && (a_bind & ~geometry) == 0;
			}
			return a_bind == D3D11_BIND_SHADER_RESOURCE;
		}

		Outcome SubjectOf(ID3D11Resource* a_resource, const void* a_object, Subject& a_out)
		{
			// Static geometry is filled once and only copied after that.
			if (Engine::Tripwire::GeometryOf(a_object) || Engine::Tripwire::GeometryOf(a_resource))
				return Outcome::Exempt;
			// The graph's rule goes first, then the creator's note, which a write overrides.
			for (const void* object : { a_object, static_cast<const void*>(a_resource) }) {
				if (const auto graph = object ? Engine::Tripwire::GraphResourceOf(object) : nullptr) {
					if (!graph->IsRenderGraphManaged())
						return Outcome::Exempt;
					const bool written = WrittenSince(a_object) || (a_resource != a_object && WrittenSince(a_resource));
					if (!written && Noted(Immutables(), graph.get()))
						return Outcome::Exempt;
					a_out.type = "graph-managed";
					a_out.name = graph->GetName();
					a_out.detail = written ? "an ORG resource the graph manages, written since it was made" : "an ORG resource the graph manages";
					return Outcome::Report;
				}
			}
			Engine::Native::ResourceFacts facts;
			if (!Engine::Native::DescribeFacts(a_object, facts))
				return Outcome::Unknown;
			if (facts.usage == D3D11_USAGE_IMMUTABLE)
				return Outcome::Exempt;
			// A streaming window is filled before its shell shows it.
			if (facts.streamed && !facts.written)
				return Outcome::Exempt;
			// The context moves a texture that only shaders read back to shader-read after each write, ahead of the frame's own work. Geometry
			// has no such rule.
			const bool settled = facts.dimension != D3D11_RESOURCE_DIMENSION_BUFFER || (facts.initialData && !facts.written);
			if (settled && ShapeExempt(facts.bindFlags, facts.dimension))
				return Outcome::Exempt;
			a_out.detail = fmt::format("bind {:#x}, usage {}, dimension {}, {}{}", facts.bindFlags, facts.usage, facts.dimension,
				facts.initialData ? "made with data" : "made without data", facts.written ? ", written since" : "");
			a_out.name = NameOf(a_resource);
			if (a_out.name.empty())
				a_out.name = "(unnamed)";
			return Outcome::Report;
		}

		/** @brief Stops the game where mismatches do (Frame::Driver::MismatchFatal). Other builds warn once per site and resource. */
		void Raise(const std::source_location& a_where, std::string_view a_what, const Subject& a_subject)
		{
			const auto site = SiteOf(a_where);
			const auto text = fmt::format("{} at {} reads \"{}\" ({}: {}) {}; no pass declared it", a_what, site, a_subject.name, a_subject.type,
				a_subject.detail, ContextOf());
			if (Frame::Driver::MismatchFatal())
				Fatal("undeclared access", text);
			static std::mutex s_mutex;
			static std::set<std::string> s_logged;
			std::scoped_lock lock(s_mutex);
			if (s_logged.insert(fmt::format("{}|{}", site, a_subject.name)).second)
				logger::warn("[ORG] undeclared access: {} (logged once per site and resource)", text);
		}

		void Check(ID3D11Resource* a_resource, const void* a_object, std::string_view a_what, const std::source_location& a_where)
		{
			Subject subject;
			if (SubjectOf(a_resource, a_object, subject) == Outcome::Report)
				Raise(a_where, a_what, subject);
		}
	}

	bool On()
	{
#if defined(CS_RELEASE_PROFILE)
		return false;
#else
		return true;
#endif
	}

	void NoteView(ID3D11ShaderResourceView* a_view, std::string_view a_what, std::source_location a_where)
	{
		// The raw index is only the fallback until the build that declares the read is attached.
		if (!a_view || t_declaredView)
			return;
		winrt::com_ptr<ID3D11Resource> resource;
		a_view->GetResource(resource.put());
		Check(resource.get(), a_view, a_what, a_where);
	}

	void NoteBuffer(ID3D11Buffer* a_buffer, std::string_view a_what, std::source_location a_where)
	{
		if (a_buffer)
			Check(a_buffer, a_buffer, a_what, a_where);
	}

	void NoteResource(const org::Resource& a_resource, std::string_view a_what, std::source_location a_where)
	{
		// Nothing orders a feedback buffer's writers and readers.
		if (!a_resource.IsRenderGraphManaged() || Noted(Immutables(), &a_resource) || Noted(Feedbacks(), &a_resource))
			return;
		Raise(a_where, a_what, { "graph-managed", a_resource.GetName(), "an ORG resource the graph manages" });
	}

	void NoteRhiBuffer(std::uint32_t a_index, std::uint32_t a_generation, std::source_location a_where)
	{
		Raise(a_where, "BufferRefOf",
			{ "BasicRHI buffer by handle", fmt::format("BasicRHI buffer {}.{}", a_index, a_generation),
				"a ref by handle; the graph cannot tell which resource or pass it belongs to" });
	}

	void NoteImmutable(const std::shared_ptr<org::Resource>& a_resource)
	{
		Note(Immutables(), a_resource);
	}

	void NoteHostFeedback(const std::shared_ptr<org::Resource>& a_resource)
	{
		Note(Feedbacks(), a_resource);
	}

	DeclaredViewScope::DeclaredViewScope() :
		previous(std::exchange(t_declaredView, true))
	{}

	DeclaredViewScope::~DeclaredViewScope()
	{
		t_declaredView = previous;
	}

	EpochScope::EpochScope(const char* a_label) :
		previous(std::exchange(t_epoch, a_label))
	{}

	EpochScope::~EpochScope()
	{
		t_epoch = previous;
	}
}
