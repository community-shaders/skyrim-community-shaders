#pragma once

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/Engine/Targets/EngineTargetSet.h"
#include "Snapshot/EngineReads.h"

#include "Globals.h"
#include "RenderGraph/Engine/Engine.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "RenderGraph/Engine/Targets/EngineTargets.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ImageRegistry.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/D3D.h"
#include "Utils/GameThread.h"
#include "RenderGraph/DxgiFormats.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <optional>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

/**
* @brief Shared by the engine target set's files (EngineTargetSet.cpp and EngineTarget*.cpp): its records and state, the engine's
* fields, and the helpers more than one of them uses. Only those files include it.
*/
namespace RenderGraph::Engine::Targets
{
	namespace detail
	{
		using RE::BSGraphics::CubeMapRenderTargetProperties;
		using RE::BSGraphics::DepthStencilTargetProperties;
		using RE::BSGraphics::RenderTargetProperties;
		using RT = RE::RENDER_TARGET;
		using Frame::Vars::Extent2D;

		inline constexpr std::string_view kWriter = "engine target set";
		inline constexpr std::uint32_t kFramebuffer = RT::kFRAMEBUFFER;
		inline constexpr std::uint32_t kMain = RT::kMAIN;
		inline constexpr std::uint32_t kNoiseVolume = RE::RENDER_TARGETS_3D::kVOLUMETRIC_LIGHTING_NOISE;

		// --- The targets nothing uses. They have no memory in both modes. ---

		/** @brief A render target kept without memory, and why nothing uses it. */
		struct UnbackedColour
		{
			std::uint32_t target;
			const char* users;  // who would use it, and what they use instead
		};

		// Every target not listed is backed.
		inline constexpr std::array kUnbackedColours{
			UnbackedColour{ RT::kSAO, "none: the image-space port draws SAO into ImageSpace::SAO (Frame::Resources)" },
			UnbackedColour{ RT::kSAO_RAWAO, "none: the raw AO history is ImageSpace::SAORawAO0/1 (Frame::Resources)" },
			UnbackedColour{ RT::kSAO_RAWAO_PREVIOUS, "none: the raw AO history is ImageSpace::SAORawAO0/1 (Frame::Resources)" },
			UnbackedColour{ RT::kSAO_TEMP_BLUR, "none: the SAO blur draws into ImageSpace::SAOBlurTemp" },
			UnbackedColour{ RT::kTEMPORAL_AA_ACCUMULATION_1, "the engine's clear at a TAA reset only (dropped); TAA's history is ImageSpace::TAAHistory0/1" },
			UnbackedColour{ RT::kTEMPORAL_AA_ACCUMULATION_2, "the engine's clear at a TAA reset only (dropped); TAA's history is ImageSpace::TAAHistory0/1" },
			UnbackedColour{ RT::kTEMPORAL_AA_UI_ACCUMULATION_1, "the engine's clears only (dropped); TAA's UI form keeps its history in ImageSpace::TAAHistory0/1" },
			UnbackedColour{ RT::kTEMPORAL_AA_UI_ACCUMULATION_2, "the engine's clears only (dropped); TAA's UI form keeps its history in ImageSpace::TAAHistory0/1" },
			UnbackedColour{ RT::kIMAGESPACE_TEMP_COPY, "none: only a name in the post chain's routes; the chain works in place" },
			UnbackedColour{ RT::kSCREENSHOT, "none: the Screenshot feature saves the frame, and the engine's copies into it never run" },
			UnbackedColour{ RT::kMAIN_ONLY_ALPHA, "the engine's clear at a TAA reset only (dropped); nothing draws into it, so the SSR ray march reads black" },
			UnbackedColour{ RT::kSNOW_SPECALPHA, "none: CS keeps the improved snow pass off, and the SAO composite does not read it" },
			UnbackedColour{ RT::kIMAGESPACE_TEMP_COPY2, "none: the post chain works in place, with ImageSpace::LdrScratch for its copies" },
			UnbackedColour{ RT::kGETHIT_BUFFER, "none: the get-hit step draws into ImageSpace::GetHitA/B" },
			UnbackedColour{ RT::kGETHIT_BLURSWAP, "none: the get-hit step draws into ImageSpace::GetHitSwap" },
			UnbackedColour{ RT::kLDR_BLURSWAP, "none: depth of field draws into ImageSpace::DofBlurSwap" },
			UnbackedColour{ RT::kLDR_DOWNSAMPLE0, "none: depth of field draws into ImageSpace::DofDownsample" },
			UnbackedColour{ RT::kNORMAL_TAAMASK_SSRMASK_DOWNSAMPLED, "the engine's frame clear only (dropped); SSR reads ImageSpace::SSRMaskDownsampled" },
		};

		// The volumetric lighting accumulation volumes (RENDER_TARGETS_3D 0 and 1).
		inline constexpr const char* kUnbackedVolume = "none: the volumetric lighting port draws VolumetricLighting::Volume";

		/** @brief Whether a_index is a volumetric lighting accumulation volume, which has no memory. */
		bool UnbackedVolume(std::uint32_t a_index);

		// --- Fields ---

		/** @brief One engine field: the current version's object behind it, the handle the field holds, and what the handle reports. */
		template <class T, class D>
		struct FieldObject
		{
			winrt::com_ptr<T> object;  // null for an unbacked handle
			winrt::com_ptr<T> handle;  // made once; the field holds it from InstallHandles on
			D desc{};
			bool used = false;  // the target has this field
		};

		using TextureField = FieldObject<ID3D11Texture2D, D3D11_TEXTURE2D_DESC>;
		using VolumeField = FieldObject<ID3D11Texture3D, D3D11_TEXTURE3D_DESC>;
		using RtvField = FieldObject<ID3D11RenderTargetView, D3D11_RENDER_TARGET_VIEW_DESC>;
		using SrvField = FieldObject<ID3D11ShaderResourceView, D3D11_SHADER_RESOURCE_VIEW_DESC>;
		using UavField = FieldObject<ID3D11UnorderedAccessView, D3D11_UNORDERED_ACCESS_VIEW_DESC>;
		using DsvField = FieldObject<ID3D11DepthStencilView, D3D11_DEPTH_STENCIL_VIEW_DESC>;

		enum class Mode : std::uint8_t
		{
			Unknown,      // the engine never made it
			Backed,       // a declared texture
			Unbacked,     // a handle over nothing (kUnbackedColours)
			EngineOwned,  // the engine's own D3D11 objects
			MipView,      // views of a backed source's mip
		};

		struct ColourRecord
		{
			RenderTargetProperties props{};
			bool known = false;
			bool made = false;  // the engine made it in a set; a planned target is known without it
			Mode mode = Mode::Unknown;
			const UnbackedColour* unbacked = nullptr;
			DXGI_FORMAT copyFormat = DXGI_FORMAT_UNKNOWN;
			Frame::DeclaredTexture2D main;
			Frame::DeclaredTexture2D copy;
			TextureField texture;
			TextureField textureCopy;
			RtvField rtv;
			SrvField srv;
			SrvField srvCopy;
			UavField uav;
		};

		struct DepthRecord
		{
			DepthStencilTargetProperties props{};
			bool known = false;
			Frame::DeclaredTexture2D main;
			TextureField texture;
			std::array<DsvField, kMaxDepthSlices> views;
			std::array<DsvField, kMaxDepthSlices> readOnlyViews;
			SrvField depthSrv;
			SrvField stencilSrv;
		};

		struct CubeRecord
		{
			CubeMapRenderTargetProperties props{};
			bool known = false;
			Frame::DeclaredTexture2D main;
			TextureField texture;
			std::array<RtvField, 6> faces;
			SrvField srv;
		};

		struct VolumeRecord
		{
			bool known = false;  // its handles exist
			Shape shape{};
			Frame::DeclaredTexture3D main;
			VolumeField texture;
			SrvField srv;
			UavField uav;
		};

		/** @brief What the engine keeps of its size in BSGraphics::State. */
		struct EngineSize
		{
			std::uint32_t width = 0;
			std::uint32_t height = 0;
			std::uint32_t viewport[2]{};
		};

		/**
		* @brief How the engine sizes one axis of a target, learned from its own set when another plugin sizes the target unlike the
		* stock engine (HDLocalMap makes the local map full size): the screen's side shifted right by shift, or a fixed size.
		*/
		struct AxisRule
		{
			bool fixed = false;
			std::uint32_t value = 0;  // the shift, or the fixed size

			std::uint32_t For(std::uint32_t a_side) const { return fixed ? value : a_side >> value; }
		};

		/** @brief A learned size for one target; unset (the stock rule) when learned is false. */
		struct SizeRule
		{
			bool learned = false;
			AxisRule width, height;
		};

		struct SetState
		{
			std::array<ColourRecord, kColourSlots> colours;
			std::array<DepthRecord, kDepthSlots> depths;
			std::array<CubeRecord, kCubeSlots> cubes;
			std::array<VolumeRecord, kVolumeSlots> volumes;
			std::array<std::optional<Plan>, kColourSlots> plans;
			bool inSet = false;
			ShapeTable adopted{};  // what the field handles point at
			EngineSize adoptedSize{};
			EngineSize wanted{};  // what the engine asked for at the last set
			std::unordered_map<const void*, TargetRef> identify;
			// The INI values BSShaderRenderTargets::Create sizes targets with (SizesFor). Read at DeclareSet.
			struct SizeSettings
			{
				std::uint32_t shadowMaskQuarter = 0;
				std::uint32_t reflectionDivider = 0;
				Extent2D screenshot{}, screenshotWide{};
				// Targets the engine's set sizes unlike the stock rules, learned at DeclareSet (CheckSizes).
				std::array<SizeRule, kColourSlots> colourRules{};
				std::array<SizeRule, kDepthSlots> depthRules{};
			} sizeSettings;
		};

		/** @brief The set's state. Never destroyed. */
		SetState& Set();

		extern std::atomic<bool> g_declared;
		extern std::atomic<bool> g_handles;
		extern std::atomic<std::uint32_t> g_framebufferFormat;

		RE::BSGraphics::Renderer* Renderer();
		RE::BSGraphics::RenderTargetData& ColourData(std::uint32_t a_index);
		RE::BSGraphics::DepthStencilData& DepthData(std::uint32_t a_index);
		RE::BSGraphics::CubemapRenderTargetData& CubeData(std::uint32_t a_index);
		void AliasWindowViews();

		/** @brief Texture3DTargetData as Create3DRenderTarget fills it. CommonLib names these fields unk*. */
		struct VolumeFields
		{
			ID3D11Texture3D* texture;        // 00
			ID3D11UnorderedAccessView* uav;  // 08, every depth slice of mip 0
			ID3D11ShaderResourceView* srv;   // 10
			std::uint32_t created;           // 18, set to 1 once the texture exists
			std::uint32_t pad1C;             // 1C
		};
		static_assert(sizeof(VolumeFields) == sizeof(RE::BSGraphics::Texture3DTargetData));

		VolumeFields& VolumeFieldsOf(std::uint32_t a_index);

		std::string ColourName(std::uint32_t a_index);
		std::string DepthName(std::uint32_t a_index);
		std::string CubeName(std::uint32_t a_index);
		std::string VolumeName(std::uint32_t a_index);

		template <class T>
		void ReleaseField(T*& a_field)
		{
			if (a_field) {
				a_field->Release();
				a_field = nullptr;
			}
		}

		/** @brief The field takes its own reference to a_object. */
		template <class T>
		void PutField(T*& a_field, T* a_object)
		{
			if (a_object)
				a_object->AddRef();
			a_field = a_object;
		}

		// --- Formats, descriptions, shapes and the engine's size (EngineTargetShapes.cpp) ---

		struct DepthFormats
		{
			DXGI_FORMAT texture, dsv, srv;
		};

		DepthFormats FormatsOf(const DepthStencilTargetProperties& a_props);
		DXGI_FORMAT SwapChainFormat();
		D3D11_TEXTURE2D_DESC Desc2D(const Shape& a_shape);
		D3D11_TEXTURE3D_DESC Desc3D(const Shape& a_shape);
		Shape CopyShape(const Shape& a_colour, DXGI_FORMAT a_copyFormat);
		ShapeTable BuildTable(const Extent2D& a_display);
		Extent2D ScreenSize();
		EngineSize ReadEngineSize();
		void WriteEngineSize(const EngineSize& a_size);
		void WriteGameScreenSize(const EngineSize& a_size);
		void RaiseShapeVariables(const ShapeTable& a_table, const Extent2D& a_display);
		void RaiseFromFields();

		// --- Objects and handles (EngineTargetObjects.cpp) ---

		ID3D11Device* Device();
		HRESULT DeviceView(ID3D11Resource* a_resource, const D3D11_RENDER_TARGET_VIEW_DESC& a_desc, winrt::com_ptr<ID3D11RenderTargetView>& a_out);
		HRESULT DeviceView(ID3D11Resource* a_resource, const D3D11_SHADER_RESOURCE_VIEW_DESC& a_desc, winrt::com_ptr<ID3D11ShaderResourceView>& a_out);
		HRESULT DeviceView(ID3D11Resource* a_resource, const D3D11_UNORDERED_ACCESS_VIEW_DESC& a_desc, winrt::com_ptr<ID3D11UnorderedAccessView>& a_out);
		HRESULT DeviceView(ID3D11Resource* a_resource, const D3D11_DEPTH_STENCIL_VIEW_DESC& a_desc, winrt::com_ptr<ID3D11DepthStencilView>& a_out);

		/** @brief A view of a_resource, or none over nothing (an unbacked handle). Fatal when D3D11 refuses it. */
		template <class T, class D>
		void MakeView(FieldObject<T, D>& a_field, ID3D11Resource* a_resource, const D& a_desc, const std::string& a_name)
		{
			a_field.used = true;
			a_field.desc = a_desc;
			a_field.object = nullptr;
			if (!a_resource)
				return;
			if (FAILED(DeviceView(a_resource, a_desc, a_field.object)) || !a_field.object)
				RenderGraph::Fatal("engine targets", fmt::format("{} could not be made", a_name));
			Util::SetResourceName(a_field.object.get(), "%s", a_name.c_str());
		}

		/** @brief A declared twin's own object for the field. Its description is the object's. */
		template <class T, class D>
		void TakeObject(FieldObject<T, D>& a_field, T* a_object, const std::string& a_name)
		{
			if (!a_object)
				RenderGraph::Fatal("engine targets", fmt::format("{} has no D3D11 export", a_name));
			if (Tripwire::IsHandle(a_object) && !Native::Active())
				RenderGraph::Fatal("engine targets", fmt::format("{}'s D3D11 export is a tripwire handle, not DXVK's object", a_name));
			a_field.used = true;
			a_field.object = nullptr;
			a_field.object.copy_from(a_object);
			a_object->GetDesc(&a_field.desc);
		}

		void BuildColour(std::uint32_t a_index, const Shape& a_shape);
		void BuildDepth(std::uint32_t a_index);
		void BuildCube(std::uint32_t a_index);

		Tripwire::Options HandleOptions(std::string a_name, std::shared_ptr<org::Resource> a_graph);
		winrt::com_ptr<ID3D11RenderTargetView> TripwireView(ID3D11Resource* a_resource, const D3D11_RENDER_TARGET_VIEW_DESC& a_desc, Tripwire::Options a_options,
			ID3D11RenderTargetView* a_wrap);
		winrt::com_ptr<ID3D11ShaderResourceView> TripwireView(ID3D11Resource* a_resource, const D3D11_SHADER_RESOURCE_VIEW_DESC& a_desc, Tripwire::Options a_options,
			ID3D11ShaderResourceView* a_wrap);
		winrt::com_ptr<ID3D11UnorderedAccessView> TripwireView(ID3D11Resource* a_resource, const D3D11_UNORDERED_ACCESS_VIEW_DESC& a_desc, Tripwire::Options a_options,
			ID3D11UnorderedAccessView* a_wrap);
		winrt::com_ptr<ID3D11DepthStencilView> TripwireView(ID3D11Resource* a_resource, const D3D11_DEPTH_STENCIL_VIEW_DESC& a_desc, Tripwire::Options a_options,
			ID3D11DepthStencilView* a_wrap);
		void MakeHandle(TextureField& a_field, const std::string& a_name, const std::shared_ptr<org::Resource>& a_graph);
		void MakeHandle(VolumeField& a_field, const std::string& a_name, const std::shared_ptr<org::Resource>& a_graph);

		/** @brief A view handle answers GetResource with a_texture, the field's texture handle. */
		template <class T, class D>
		void MakeHandle(FieldObject<T, D>& a_field, ID3D11Resource* a_texture, const std::string& a_name, const std::shared_ptr<org::Resource>& a_graph)
		{
			if (!a_field.used || a_field.handle)
				return;
			a_field.handle = TripwireView(a_texture, a_field.desc, HandleOptions(a_name, a_graph), a_field.object.get());
		}

		/**
		* @brief Before the handles exist, the field holds the version's own object (or the unbacked handle, which has none). Native
		* mode installs the handles at once, so this is only the guest window until the state setup hook.
		*/
		template <class T, class D>
		void PutObject(T*& a_field, FieldObject<T, D>& a_object, const std::string& a_name, const std::shared_ptr<org::Resource>& a_graph)
		{
			if (!a_object.used)
				return;
			if (!a_object.object) {
				if constexpr (std::is_same_v<T, ID3D11Texture2D> || std::is_same_v<T, ID3D11Texture3D>)
					MakeHandle(a_object, a_name, a_graph);
				PutField(a_field, a_object.handle.get());
				return;
			}
			PutField(a_field, a_object.object.get());
		}

		/** @brief At a later set: a field the engine released gets its handle back. Anything else in it is fatal. */
		template <class T, class D>
		void RefillField(T*& a_field, const FieldObject<T, D>& a_object, std::string_view a_name)
		{
			if (!a_object.handle || a_field == a_object.handle.get())
				return;
			if (a_field)
				RenderGraph::Fatal("engine targets", fmt::format("{}'s field holds another object at the engine's new set (a feature changed it)", a_name));
			PutField(a_field, a_object.handle.get());
		}

		/** @brief The engine's fields are typed as REX::W32 twins of the D3D11 interfaces; these take them as what they hold. */
		template <class W, class T, class D>
			requires(!std::is_base_of_v<IUnknown, W>)
		void PutObject(W*& a_field, FieldObject<T, D>& a_object, const std::string& a_name, const std::shared_ptr<org::Resource>& a_graph)
		{
			PutObject(reinterpret_cast<T*&>(a_field), a_object, a_name, a_graph);
		}

		template <class W, class T, class D>
			requires(!std::is_base_of_v<IUnknown, W>)
		void RefillField(W*& a_field, const FieldObject<T, D>& a_object, std::string_view a_name)
		{
			RefillField(reinterpret_cast<T*&>(a_field), a_object, a_name);
		}

		void Note(const void* a_handle, TargetRef a_ref);
		std::shared_ptr<org::Resource> GraphOf(const Frame::DeclaredTexture2D& a_twin);
		std::shared_ptr<org::Resource> GraphOf(const Frame::DeclaredTexture3D& a_twin);
		void ColourHandles(std::uint32_t a_index);
		void DepthHandles(std::uint32_t a_index);
		void CubeHandles(std::uint32_t a_index);
		void MakeUnbackedVolume(std::uint32_t a_index, const Shape& a_shape);
		void FillVolume(std::uint32_t a_index);
		void OnVersionsAdopted();

		// --- The engine's sizes (EngineTargetSizes.cpp) ---

		inline constexpr std::uint32_t kLuminanceFirst = RT::kHDR_DOWNSAMPLE0;
		inline constexpr std::uint32_t kLuminanceLast = RT::kHDR_DOWNSAMPLE13;
		inline constexpr std::uint32_t kSaoCameraZ = RT::kSAO_CAMERAZ;
		inline constexpr std::uint32_t kSaoMipFirst = RT::kSAO_CAMERAZ_MIP_LEVEL_0;
		inline constexpr std::uint32_t kSaoMipCount = 12;

		/** @brief The extents one run of the engine's set made, caught by the create detours while CheckSizes probes (Probing). */
		struct ProbeSet
		{
			std::array<Extent2D, kColourSlots> colours{};
			std::array<Extent2D, kDepthSlots> depths{};
		};

		// Main thread, inside DeclareSet only, before any render thread runs.
		extern ProbeSet* g_probe;

		std::uint32_t IniInteger(const char* a_name);
		Shape NoiseShape();
		SetState::SizeSettings ReadSizeSettings();
		void CheckSizes(const Extent2D& a_first);

		// --- The create detours (EngineTargetDetours.cpp) and the declaration (EngineTargetDeclare.cpp) ---

		std::string LaterSetTarget(const std::string& a_name);
		/**
		* @brief Fatal unless a depth target's slice count fits the record's view arrays (1 to kMaxDepthSlices). Every set checks it, the
		* first one and each later one, since a later set can ask for another count.
		*/
		void CheckDepthSlices(std::uint32_t a_index, std::uint32_t a_slices);
		void ReleaseEngineColour(RE::BSGraphics::RenderTargetData& a_data, bool a_viewsOnly);
	}

	// The files' shared helpers are found from the set's namespace, as the file-local ones are.
	using namespace detail;
}
