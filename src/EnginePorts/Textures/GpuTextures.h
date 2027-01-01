#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <source_location>
#include <span>
#include <string>
#include <vector>

#include <Render/Runtime/NullViews.h>

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Async/EventQueue.h"
#include "Utils/Resolved.h"

struct ID3D11ShaderResourceView;

namespace DCLF
{
	/**
	 * @brief Shader-visible descriptors for the game's textures and samplers. Each D3D11 view is imported once, and every index comes with
	 * ownership of its descriptor and view.
	 *
	 * An import can take milliseconds, because it waits on the driver. So Request leaves it to the import lane, and
	 * an object still waiting is not drawn. ResolveBinding imports inline for the frame's own textures, whose draws cannot be deferred.
	 *
	 * ORG may move a graph texture. That supersedes the import, which keeps the old memory until its last owner goes.
	 */
	class GpuTextures
	{
	public:
		static constexpr std::uint32_t kInvalid = ~0u;

		/** @brief Where taking over a texture that the game loaded went wrong. */
		enum class ImportFailure : std::uint32_t
		{
			None,
			NotImage,
			Import,
			View,
			Count
		};

		struct Stats
		{
			std::uint32_t cached = 0;
			std::uint32_t registrySlots = 0;
			std::uint64_t cleanupPending = 0;
			std::uint64_t importedAsync = 0;
			std::uint32_t requestsPending = 0;
			std::uint64_t requestsAnswered = 0;
		};
		struct Binding
		{
			std::uint32_t index = kInvalid;
			std::shared_ptr<const void> owner;
			bool pending = false;
			explicit operator bool() const { return index != kInvalid; }
		};
		/**
		 * @brief Ready, or Never for a texture whose import failed and is given up: then the binding is the empty texture of the view's kind (kInvalid
		 * for a kind no material reads), and its owner is superseded once the texture loads after all. An import that failed and is tried again is
		 * not answered until then.
		 */
		struct Reply
		{
			ID3D11ShaderResourceView* view = nullptr;  // an identity
			std::uint64_t cookie = 0;
			Binding binding;
			Util::Answer answer = Util::Answer::Ready;
		};
		using Replies = RenderGraph::Frame::EventQueue<Reply, 1024>;
		static constexpr std::uint32_t kEngineSamplerCount = 4 * 5;  // the engine's (address mode, filter mode) table
		/** @brief The anisotropic wrap sampler at a low anisotropy, for the alpha test of shadow casters. */
		static constexpr std::uint32_t kShadowAlphaSampler = kEngineSamplerCount;
		static constexpr std::uint32_t kSamplerCount = kEngineSamplerCount + 1;
		/** @brief The engine's are at address * 5 + filter. */
		using EngineSamplers = std::array<Binding, kSamplerCount>;
		/** @brief Bindings that never change once made. */
		struct FixedBindings
		{
			Binding null;      // of a Texture2D
			Binding nullCube;  // of a TextureCube
			EngineSamplers samplers{};
		};

		/** @brief Who first asked for a view, for diagnostics. */
		enum class Source : std::uint32_t
		{
			Material = 0,  // + the slot
			Feature = 16,  // + its index
			Projected = 32,
			Mask = 48,
			FrameSlot = 64,     // + N
			FamilyHeader = 96,  // + the header's index
			ShadowDiffuse = 192,
			ImGui = 256,
			Scaleform = 257,
			CloudMaps = 258,
			PhysicalSky = 259,
			VolumetricClouds = 260,
			DeferredComposite = 261,
		};

		static constexpr std::uint32_t Tag(Source a_source, std::uint32_t a_offset = 0) { return static_cast<std::uint32_t>(a_source) + a_offset; }

		/** @brief A shader resource's declared dimension. A cube, 3D or array read through a 2D descriptor is undefined, and AMD loses the device on it. */
		enum class ViewKind : std::uint8_t
		{
			Texture2D,
			Texture2DArray,
			Texture3D,
			Cube,
			Buffer,
		};

		static GpuTextures& Get();

		/** @brief The scene renderer's: runs a_run once a streamed texture's first window is there. Set at static initialisation. */
		static inline bool (*postGate)(std::uint64_t a_texture, std::function<void()> a_run) = nullptr;

		/**
		 * @brief Imports inline if needed. No view is Empty. A texture whose import or full window is on its way is Pending, one whose load is tried
		 * again Failed, and one that is given up Never. For a register that must read something, see OrNull.
		 */
		Util::Resolved<Binding> ResolveBinding(ID3D11ShaderResourceView* a_view, std::uint32_t a_sourceTag = ~0u,
			std::source_location a_where = std::source_location::current());

		/**
		 * @brief ResolveBinding for a holder that follows a streamed texture's window. It takes the window there is now, and is Pending before the
		 * first. When the window changes the import is superseded (RelocatedViews, Superseded), and the holder resolves again.
		 */
		Util::Resolved<Binding> ResolveFollowingWindow(ID3D11ShaderResourceView* a_view, std::uint32_t a_sourceTag = ~0u,
			std::source_location a_where = std::source_location::current());

		/**
		 * @brief a_import, or a_kind's null view when the import is of another kind: some files are, and a shader's read of such a
		 * descriptor is undefined, where D3D11 reads zero. a_import is ResolveBinding's or a reply's, whose owner is an import. Any thread that
		 * resolves.
		 */
		Binding OfKind(Binding a_import, ViewKind a_kind);

		/**
		 * @brief a_resolved, or a_kind's null view for an empty slot, a texture of another kind or one that can never be read. What is still waited for stays so:
		 * drawn as zero it would show, or bake, the wrong image.
		 */
		Util::Resolved<Binding> OrNull(Util::Resolved<Binding> a_resolved, ViewKind a_kind = ViewKind::Texture2D);

		/** @brief Whether the texture is importing or streaming in. */
		static bool OnItsWay(const Util::Outcome& a_outcome) { return a_outcome.Waits() && a_outcome.wake != Util::Wake::ContextPublished; }

		/** @brief For logs. Takes the registry lock. */
		static std::string DescribeFailure(ID3D11ShaderResourceView* a_view, std::uint32_t a_slot, const Util::Outcome& a_outcome);

		static std::string SourceName(std::uint32_t a_tag);

		/** @brief Answers into a_replies later. a_view must be alive at the call. Any thread. */
		void Request(ID3D11ShaderResourceView* a_view, std::uint32_t a_sourceTag, Replies& a_replies, std::uint64_t a_cookie);

		/** @brief Publishes what the import lane imports with, and the fixed bindings. Render thread, outside an epoch. */
		void PublishImportContext();

		/** @brief The bindings last published, or null before the first. Any thread. */
		std::shared_ptr<const FixedBindings> Fixed() const;

		/** @brief One owner of a_owners, whose last release runs on the published cleanup queue. Any thread. */
		std::shared_ptr<const void> Seal(std::vector<std::shared_ptr<const void>> a_owners) const;

		/**
		 * @brief The heap index of a null view, which reads zero and has zero size, of the kind the shader declares. kInvalid before the graph is
		 * up. It lives as long as the device, so it needs no owner. Sampling one through another dimension is undefined on D3D12, and a null
		 * texture read as a buffer is not zero on every GPU, RDNA for one. Any thread.
		 */
		std::uint32_t NullIndex(org::runtime::NullViewKind a_kind = org::runtime::NullViewKind::Texture2D);
		std::uint32_t NullIndex(ViewKind a_kind) { return NullIndex(NullKindOf(a_kind)); }
		static constexpr org::runtime::NullViewKind NullKindOf(ViewKind a_kind)
		{
			using Null = org::runtime::NullViewKind;
			switch (a_kind) {
			case ViewKind::Cube:
				return Null::TextureCube;
			case ViewKind::Texture3D:
				return Null::Texture3D;
			case ViewKind::Texture2DArray:
				return Null::Texture2DArray;
			case ViewKind::Buffer:
				return Null::StructuredBuffer;
			default:
				return Null::Texture2D;
			}
		}

		/** @brief One of the engine's samplers. Invalid for modes that DCLF doesn't use, and before the engine made them. Any thread. */
		Binding SamplerBinding(std::uint32_t a_addressMode, std::uint32_t a_filterMode);

		/**
		 * @brief Views superseded since a_cursor, which it advances, and failed ones that can be imported again. False when the log no longer
		 * reaches a_cursor, so every binding should be resolved again. Any thread.
		 */
		bool RelocatedViews(std::uint64_t& a_cursor, std::vector<ID3D11ShaderResourceView*>& a_out) const;

		/**
		 * @brief The view names another image now: a streamed texture got a new window, or a resize gave an engine target a new version. Its import
		 * is superseded, and a failure that may have passed forgotten. Also called when a file is given up, so that who waits for it is told.
		 * a_view is an identity, never dereferenced. Any thread.
		 */
		void NoteViewChanged(const ID3D11ShaderResourceView* a_view);

		/** @brief Any thread. */
		static bool Superseded(const void* a_owner);

		/** @brief The kind of the import's file, which need not be the one its slot is for. Any thread. */
		static ViewKind KindOf(const void* a_owner);

		/** @brief For reports. An identity, or null. */
		static const void* ImportedWindow(const void* a_owner);

		/** @brief For reports. */
		static std::uint32_t ImportedIndex(const void* a_owner);

		Stats GetStats() const;

		/** @brief For reports: how many requests are not answered yet, and where the oldest a_max wait. Any thread. */
		std::string DescribeWaiting(std::size_t a_max) const;

		/** @brief For reports: the session's textures that the game loaded and we could not take over, also when there are none. Any thread. */
		std::string DescribeFailures() const;

		~GpuTextures();

	private:
		GpuTextures();
		Util::Resolved<Binding> Resolve(ID3D11ShaderResourceView* a_view, std::uint32_t a_sourceTag, std::source_location a_where, bool a_pinFull);

		struct Impl;
		std::unique_ptr<Impl> impl;
	};
}
