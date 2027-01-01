#pragma once

#include "EnginePorts/Targets/EngineTargetSet.h"
#include "Snapshot/EngineReads.h"

#include "EnginePorts/Targets/EngineTargets.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "Globals.h"
#include "RenderGraph/DxgiFormats.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ImageRegistry.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/D3D.h"
#include "Utils/GameThread.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <optional>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

/** @brief Shared by the engine target set's files. Only those include it. */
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
		inline constexpr std::uint32_t kMainDepth = RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN;
		inline constexpr std::uint32_t kNoiseVolume = RE::RENDER_TARGETS_3D::kVOLUMETRIC_LIGHTING_NOISE;

		/** @brief A render target nothing uses, which has no memory. */
		struct UnbackedColour
		{
			std::uint32_t target;
			const char* users;  // who would use it, and what they use instead
		};

		inline constexpr std::array kUnbackedColours{
			UnbackedColour{ RT::kSAO, "none: the image-space port draws SAO into ImageSpace::SAO" },
			UnbackedColour{ RT::kSAO_RAWAO, "none: the raw AO history is ImageSpace::SAORawAO0/1" },
			UnbackedColour{ RT::kSAO_RAWAO_PREVIOUS, "none: the raw AO history is ImageSpace::SAORawAO0/1" },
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

		inline constexpr const char* kUnbackedVolume = "none: the volumetric lighting port draws VolumetricLighting::Volume";
		/** @brief The volumetric lighting accumulation volumes (RENDER_TARGETS_3D 0 and 1). */
		bool UnbackedVolume(std::uint32_t a_index);

		/** @brief One engine field. */
		template <class T, class D>
		struct FieldObject
		{
			winrt::com_ptr<T> object;  // the current version's, null when unbacked
			winrt::com_ptr<T> handle;  // made once. The field holds it from InstallHandles on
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
			Unknown,   // the engine never made it
			Backed,    // a declared texture
			Unbacked,  // a handle over nothing (kUnbackedColours)
			MipView,   // views of a backed source's mip
		};

		struct ColourRecord
		{
			RenderTargetProperties props{};
			bool known = false;
			bool made = false;  // the engine made it in a set. A planned target is known without it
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

		/** @brief The engine's size in BSGraphics::State. */
		struct EngineSize
		{
			std::uint32_t width = 0;
			std::uint32_t height = 0;
			std::uint32_t viewport[2]{};
		};

		/**
		 * @brief How another plugin's change sizes one axis of a target, learned from the engine's set (HDLocalMap makes the local map full size): the
		 * screen's side shifted right, a fixed size, or, when neither fits, the proportion it had to the screen the game started with.
		 */
		struct AxisRule
		{
			enum class Kind : std::uint8_t
			{
				Shift,
				Fixed,
				Proportion,
			};
			Kind kind = Kind::Shift;
			std::uint32_t value = 0;  // the shift, the fixed size, or the size at a screen side of `screen`
			std::uint32_t screen = 1;

			/** @brief Rounded to the nearest texel, so a proportion gives `value` at `screen`. */
			std::uint32_t For(std::uint32_t a_side) const
			{
				switch (kind) {
				case Kind::Fixed:
					return value;
				case Kind::Proportion:
					return static_cast<std::uint32_t>((std::uint64_t(a_side) * value + screen / 2) / screen);
				default:
					return a_side >> value;
				}
			}
		};

		/** @brief The stock rule applies unless learned. */
		struct SizeRule
		{
			bool learned = false;
			AxisRule width, height;

			/** @brief Whether it is only certain at the screen the game started with. */
			bool Estimated() const { return learned && (width.kind == AxisRule::Kind::Proportion || height.kind == AxisRule::Kind::Proportion); }
		};

		struct SetState
		{
			std::array<ColourRecord, kColourSlots> colours;
			std::array<DepthRecord, kDepthSlots> depths;
			std::array<CubeRecord, kCubeSlots> cubes;
			std::array<VolumeRecord, kVolumeSlots> volumes;
			std::array<std::optional<Plan>, kColourSlots> plans;
			std::vector<std::uint32_t> storageTargets;  // PlanStorage's
			StorageCheck storageCheck = nullptr;
			ShapeTable adopted{};  // what the field handles point at
			EngineSize wanted{};   // the last resize's
			std::unordered_map<const void*, TargetRef> identify;
			// The INI values BSShaderRenderTargets::Create sizes targets with (SizesFor).
			struct SizeSettings
			{
				std::uint32_t shadowMaskQuarter = 0;
				std::uint32_t reflectionDivider = 0;
				Extent2D screenshot{}, screenshotWide{};
				// By CheckSizes.
				std::array<SizeRule, kColourSlots> colourRules{};
				std::array<SizeRule, kDepthSlots> depthRules{};
			} sizeSettings;
		};

		SetState& Set();

		/** @brief Calls a_call with every colour target the set has: mip views last, since they read their source. */
		template <class Call>
		void ForEachColour(Call&& a_call)
		{
			for (const bool views : { false, true })
				for (std::uint32_t i = 0; i < kColourSlots; ++i)
					if (const auto mode = Set().colours[i].mode; mode != Mode::Unknown && (mode == Mode::MipView) == views)
						a_call(i);
		}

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

		DxgiFormats::DepthFormats FormatsOf(const DepthStencilTargetProperties& a_props);
		D3D11_TEXTURE2D_DESC Desc2D(const Shape& a_shape);
		D3D11_TEXTURE3D_DESC Desc3D(const Shape& a_shape);
		Shape CopyShape(const Shape& a_colour, DXGI_FORMAT a_copyFormat);
		ShapeTable BuildTable(const Extent2D& a_display);
		Extent2D ScreenSize();
		EngineSize ReadEngineSize();
		void WriteGameScreenSize(const EngineSize& a_size);
		/** @brief The display's size and the shapes of the shadow maps and the reflection cubemap. */
		void RaiseMapVariables(const ShapeTable& a_table, const Extent2D& a_display);
		/** @brief The table itself, then RaiseMapVariables. */
		void RaiseShapeVariables(const ShapeTable& a_table, const Extent2D& a_display);

		/** @brief Puts every declared target's objects at version 0 in the engine's fields, in place of its own. An unbacked texture's field gets its handle. */
		void PutObjects(const ShapeTable& a_table);

		/** @brief Makes the handles, puts them in the engine's fields and tells Identify about them. */
		void PutHandles();

		/** @brief Takes a declared volume's own objects. */
		void TakeVolume(std::uint32_t a_index);

		template <class Twin>
		FrameAnchors::Texture SlotOf(const Frame::DeclaredTexture<Twin>& a_twin)
		{
			return a_twin ? FrameAnchors::Texture(a_twin->Name(), a_twin->Versioned()) : FrameAnchors::Texture{};
		}
		void MakeUnbackedVolume(std::uint32_t a_index, const Shape& a_shape);
		void FillVolume(std::uint32_t a_index);
		void OnVersionsAdopted();

		inline constexpr std::uint32_t kLuminanceFirst = RT::kHDR_DOWNSAMPLE0;
		inline constexpr std::uint32_t kLuminanceLast = RT::kHDR_DOWNSAMPLE13;
		inline constexpr std::uint32_t kSaoCameraZ = RT::kSAO_CAMERAZ;
		inline constexpr std::uint32_t kSaoMipFirst = RT::kSAO_CAMERAZ_MIP_LEVEL_0;
		inline constexpr std::uint32_t kSaoMipCount = 12;

		/** @brief The extents one run of the engine's set made, caught by the create detours while CheckSizes probes. */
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

		/** @brief Fatal unless the slices fit the record's view arrays. */
		void CheckDepthSlices(std::uint32_t a_index, std::uint32_t a_slices);
	}

	// The files' shared helpers are found from the set's namespace, as the file-local ones are.
	using namespace detail;
}
