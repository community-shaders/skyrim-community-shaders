#pragma once

#include <array>
#include <cstdint>
#include <d3d11.h>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <winrt/base.h>

#include "RenderGraph/Frame/Birth.h"

namespace RenderGraph
{
	struct TextureShape;
}

namespace org
{
	class GloballyIndexedResource;
	class RenderGraph;
	class RenderPass;
	class Resource;
	class VersionedBuffer;
	class VersionedTexture;
	class FramePlacementVersion;
	struct BufferVersion;
}

namespace org::services
{
	struct TextureVersionRequest;

	namespace passes
	{
		class PassResource;
	}
}

/**
* @brief The features' own textures and buffers, as render graph resources. Each twin owns an ORG resource named "Feature::Name", and can
* export a D3D11 texture and views of the same memory for readers outside the graphs: a native handle that follows ORG's moves
* (Native::WrapGraphTexture). Render thread, except where a function says otherwise.
*
* A twin keeps its size for life unless it is declared (Frame/Declare.h). Passes declare Graph(), or for a declared texture its slot
* Versioned(), so that a new version needs no build. The revision lane makes that version (PlanPrepare, then Prepare), and a frame's
* Begin makes it current (the slot's Adopt, then AdoptPrepared).
*/
namespace GraphResources
{
	enum class Lifetime : std::uint8_t
	{
		Transient,   // written before any read in every frame, and read only within it: aliasable unless exported
		History,     // read in a later frame: never aliased
		Persistent,  // written once or on a settings change: never aliased
	};

	/** @brief D3D11 views of a texture for readers outside the graphs. */
	enum class Export : std::uint8_t
	{
		None = 0,
		SRV = 1 << 0,
		UAV = 1 << 1,
		RTV = 1 << 2,  // 2D textures only
		DSV = 1 << 3,  // 2D depth textures and depth arrays only
	};

	constexpr Export operator|(Export a_left, Export a_right) { return static_cast<Export>(static_cast<std::uint8_t>(a_left) | static_cast<std::uint8_t>(a_right)); }

	constexpr bool Has(Export a_set, Export a_view) { return (static_cast<std::uint8_t>(a_set) & static_cast<std::uint8_t>(a_view)) != 0; }

	/** @brief A Lifetime without a default, so that Options without .lifetime do not compile. */
	struct RequiredLifetime
	{
		constexpr RequiredLifetime(Lifetime a_value) noexcept :
			value(a_value) {}
		constexpr operator Lifetime() const noexcept { return value; }
		Lifetime value;
	};

	struct Options
	{
		RequiredLifetime lifetime;
		Export d3d11 = Export::None;
		// Passes declare only the slot or published id, so a new extent is a new version and needs no graph build.
		bool versioned = false;
		// Shaders read and write the 2D texture as an array, so it has array views even with one slice.
		bool array = false;
		// What each version of a declared texture holds before its first writer. Unset: a History texture is zero, others undefined.
		RenderGraph::Frame::Birth birth;
		// The first version joins this slot instead of a new one, as kFRAMEBUFFER joins the swap chain's. Another shape class is fatal.
		std::shared_ptr<org::VersionedTexture> joinSlot;
		// For a versioned Transient whose contents must last between runs of a repeated epoch (Scaleform's scratch).
		bool contentAcrossRuns = false;
		// Its owner makes the texture again when its size changes, such as one of a set kept per size. Without this, development builds log
		// an error for an undeclared GPU-written texture of the screen's size, since it would keep that size after a resize.
		bool remadeOnResize = false;
	};

	/** @brief The graph resource names of the live twins whose memory others share within a frame. Any thread. */
	std::set<std::string, std::less<>> TransientNames();

	/** @brief One subresource's bytes for an upload: rows of texels, or of 4x4 blocks. */
	struct SubresourceData
	{
		const void* data = nullptr;
		UINT rowPitch = 0;  // in bytes
		UINT slicePitch = 0;
	};

	/** @brief A texture's width, height, and depth (3D) or slice count (2D). */
	using Extent = std::array<UINT, 3>;

	/** @brief What adoption needs of an exported twin's version. Opaque outside GraphResources.cpp. */
	struct PreparedExport;

	/** @brief What Prepare reads of a twin. Opaque outside GraphResources.cpp. */
	struct PreparePlan;

	class Resource;

	/** @brief Registers what a twin named a_name declares: a slot as the resolver, else the resource. Doing it again changes nothing. */
	void Register(org::RenderGraph& a_graph, const std::string& a_name, const std::shared_ptr<org::VersionedTexture>& a_slot,
		const std::shared_ptr<org::VersionedBuffer>& a_buffer, const std::shared_ptr<org::Resource>& a_resource);

	/** @brief By name; the one made last wins. Render thread. */
	std::map<std::string, const Resource*> LiveTextures();

	/** @brief The twin whose versions a slot has, or null. Render thread. */
	Resource* FindBySlot(std::uint64_t a_slotID);

	class Resource
	{
	public:
		Resource(const Resource&) = delete;
		Resource& operator=(const Resource&) = delete;

		/** @brief "Feature::Name". */
		const std::string& Name() const { return name; }

		/** @brief Null only while the graph does not run: a twin that cannot be made stops the game. */
		const std::shared_ptr<org::Resource>& Graph() const { return graph; }

		/** @brief The slot a versioned texture's passes declare. Null for others. */
		const std::shared_ptr<org::VersionedTexture>& Versioned() const { return slot; }

		/** @brief The slot a versioned structured buffer's passes declare. Null for others. */
		const std::shared_ptr<org::VersionedBuffer>& BufferVersions() const { return bufferSlot; }

		/** @brief As passes name it (AnchorPasses::Bind): the slot when it is versioned, else Graph(). A Builder registers it by its name. */
		operator org::services::passes::PassResource() const;

		/** @brief Registers the resource by name with a graph being built. A versioned one registers its slot as the resolver. */
		void Register(org::RenderGraph& a_graph) const;

		bool Exported() const { return options.d3d11 != Export::None; }

		/** @brief Whether each graph may alias the resource in its own pools. */
		bool Aliasable() const { return options.lifetime == Lifetime::Transient && !Exported() && !options.versioned; }

		/** @brief Whether ORG's frame placement may move its versions into shared memory. Graphs don't, since others may bind the same version. */
		bool FramePlaceable() const { return options.lifetime == Lifetime::Transient && !Exported() && options.versioned; }

		/** @brief The same for an export. It is no transient name for the read-order check, since D3D11 users read it too. */
		bool FramePlacedExport() const { return options.lifetime == Lifetime::Transient && Exported() && options.versioned; }
		bool ContentAcrossRuns() const { return options.contentAcrossRuns; }

		/** @brief The exported views of the whole resource; null when not exported. */
		ID3D11ShaderResourceView* SRV() const { return srv.get(); }
		ID3D11UnorderedAccessView* UAV() const { return uav.get(); }
		ID3D11DepthStencilView* DSV() const { return dsv.get(); }

		explicit operator bool() const { return graph != nullptr; }

		/** @brief Releases the D3D11 export, then the graph resource once the GPU is done with it. */
		void Reset();

		/** @brief Expires with the twin, for holders of a pointer to it. */
		std::weak_ptr<const void> Alive() const { return alive; }

		/** @brief A structured buffer's is its element count, one high and deep. Zeros for other buffers. Render thread. */
		virtual Extent CurrentExtent() const { return {}; }

		/** @brief Why Prepare makes no version at a_next, or nothing when it can. Any thread. */
		std::optional<std::string> WhyNotPreparable(const Extent& a_next) const;

		/** @brief Why the lane cannot make Options::birth, or nothing when it can. Render thread. */
		std::optional<std::string> WhyUnborn() const;

		/** @brief Options::birth, or the lifetime's when it is unset. Render thread. */
		RenderGraph::Frame::Birth BirthOf() const;

		/**
		* @brief Render thread. Copies what Prepare needs, so that the twin may go meanwhile. Null when WhyNotPreparable names a cause. With
		* a_keepSlots the version takes over the descriptor slots of the twin's version, which the revision writes at its adoption
		* (RevisionAdopt.cpp, WriteKeptSlots).
		*/
		std::shared_ptr<const PreparePlan> PlanPrepare(const Extent& a_next, std::shared_ptr<const org::FramePlacementVersion> a_placement,
			bool a_keepSlots = false) const;

		/**
		* @brief Any thread. Makes the version with its memory, and an exported twin's handle and views, so that adoption only moves pointers.
		* The request names the image, what it is to be filled with, and the PreparedExport as its owner. Throws when something cannot be
		* made. A colour export is zeroed even when its birth is Undefined.
		*/
		static org::services::TextureVersionRequest Prepare(const PreparePlan& a_plan);

		/**
		* @brief Render thread, at a frame boundary, after the slot adopted a_request's version. The old D3D11 side is released after
		* its last use. A version prepared for another slot is fatal.
		*/
		void AdoptPrepared(const org::services::TextureVersionRequest& a_request);

	protected:
		Resource(std::string a_name, Options a_options);
		virtual ~Resource();

		/** @brief The D3D11 shape at a_extent. False for a buffer, or when it changes the shape class. Needs the register lock. */
		virtual bool ShapeAt(const Extent& a_extent, RenderGraph::TextureShape& a_out) const;

		virtual void SetExtent(const Extent&) {}

		/** @brief WhyNotPreparable's cause, or null, when it fills a_shape. Needs the register lock. */
		const char* NotPreparableCause(const Extent& a_next, RenderGraph::TextureShape& a_shape) const;

		/** @brief Makes a texture twin's graph resource and export. Refuses a shape the graph cannot make. */
		void MakeTexture(const RenderGraph::TextureShape& a_shape);

		void NameViews() const;

		/** @brief Takes an exported version's D3D11 side. An empty one lets go of it. */
		void TakeExport(const PreparedExport& a_export);

		/** @brief Lets go of the graph resource, after its last use when D3D11 had it. */
		void ReleaseTexture();

		/** @brief Sets up a versioned texture's slot, or joins a_join's as its next version, and lists the texture (LiveTextures, FindBySlot).
		*  Fatal when the shape class or slice count differs. */
		void AdoptSlot(std::shared_ptr<org::VersionedTexture> a_join);

		std::string name;
		Options options;
		std::shared_ptr<const void> alive = std::make_shared<const int>(0);
		std::shared_ptr<org::Resource> graph;
		std::shared_ptr<org::VersionedTexture> slot;
		std::shared_ptr<org::VersionedBuffer> bufferSlot;
		winrt::com_ptr<ID3D11Resource> d3d11;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		winrt::com_ptr<ID3D11UnorderedAccessView> uav;
		winrt::com_ptr<ID3D11RenderTargetView> rtv;
		winrt::com_ptr<ID3D11DepthStencilView> dsv;
	};

	/**
	* @brief Usage must be DEFAULT. A depth texture uses a typeless format such as R24G8_TYPELESS: the image and DSV take the depth
	* format, the SRV the read format. It may have up to eight slices, and with more than one its views are arrays.
	*/
	class Texture2D : public Resource
	{
	public:
		Texture2D(const D3D11_TEXTURE2D_DESC& a_desc, std::string a_name, Options a_options);

		const D3D11_TEXTURE2D_DESC& Desc() const { return desc; }

		/** @brief Whether shaders declare it as an array, whatever its slice count. */
		bool ArrayViews() const { return options.array; }

		/** @brief The exported texture; null when not exported. */
		ID3D11Texture2D* D3D11() const { return static_cast<ID3D11Texture2D*>(d3d11.get()); }
		ID3D11RenderTargetView* RTV() const { return rtv.get(); }

		/**
		* @brief Any thread. First contents for a texture that no graph has used, one entry per subresource in D3D11CalcSubresource order. The
		* next graph submission copies them first. The bytes are copied before return. a_width and a_height default to mip 0's size.
		*/
		void Upload(std::span<const SubresourceData> a_subresources, UINT a_width = 0, UINT a_height = 0) const;

		/** @brief For a texture that is read before its first write. A declared texture is born zero instead. */
		void UploadZeros() const;

		Extent CurrentExtent() const override;

	protected:
		bool ShapeAt(const Extent& a_extent, RenderGraph::TextureShape& a_out) const override;
		void SetExtent(const Extent& a_extent) override;

	private:
		void Create();

		D3D11_TEXTURE2D_DESC desc;
	};

	/** @brief As Texture2D, without RTVs, since the image is not 2D-array compatible. */
	class Texture3D : public Resource
	{
	public:
		Texture3D(const D3D11_TEXTURE3D_DESC& a_desc, std::string a_name, Options a_options);

		const D3D11_TEXTURE3D_DESC& Desc() const { return desc; }
		ID3D11Texture3D* D3D11() const { return static_cast<ID3D11Texture3D*>(d3d11.get()); }
		/** @brief One entry per depth slice, mip by mip. Mips past the last one given are left as they are. */
		void Upload(std::span<const SubresourceData> a_depthSlices) const;

		Extent CurrentExtent() const override;

	protected:
		bool ShapeAt(const Extent& a_extent, RenderGraph::TextureShape& a_out) const override;
		void SetExtent(const Extent& a_extent) override;

	private:
		void Create();

		D3D11_TEXTURE3D_DESC desc;
	};

	/** @brief It has no D3D11 export. A versioned one gets new element counts through Frame::DeclareBuffer. */
	class StructuredBuffer : public Resource
	{
	public:
		StructuredBuffer(const D3D11_BUFFER_DESC& a_desc, UINT a_count, std::string a_name, Options a_options);

		/** @brief The current version's. Render thread. */
		UINT Count() const { return count; }
		UINT Stride() const { return stride; }
		Extent CurrentExtent() const override { return { count, 1, 1 }; }

		/** @brief Render thread, at a frame boundary, after BufferVersions() adopted a_version. */
		void AdoptVersion(const std::shared_ptr<const org::BufferVersion>& a_version, UINT a_count);

	private:
		UINT count = 0;
		UINT stride = 0;
	};
}
