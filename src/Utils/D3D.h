#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <d3d11.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <filesystem>
#include <fstream>
#include <winrt/base.h>

namespace DirectX
{
	class ScratchImage;
}

class Texture2D;

namespace Util
{
	/** @brief Releases a COM reference and sets the pointer to null. */
	template <class T>
	void ReleaseAndNull(T*& resource)
	{
		if (resource) {
			resource->Release();
			resource = nullptr;
		}
	}

	/** @brief Creates a single-mip square texture with an SRV and optional UAV. The caller owns the result. */
	Texture2D* CreateSquareTexture(uint32_t dim, DXGI_FORMAT format, bool unorderedAccess, const char* name);

	/**
	 * @brief ID3DInclude handler resolving #include paths under Data\Shaders,
	 *        shared by every HLSL compile call site in this codebase.
	 */
	struct CustomInclude : public ID3DInclude
	{
		HRESULT Open([[maybe_unused]] D3D_INCLUDE_TYPE IncludeType, LPCSTR pFileName, [[maybe_unused]] LPCVOID pParentData, LPCVOID* ppData, UINT* pBytes) override
		{
			std::filesystem::path filePath = pFileName;
			filePath = L"Data\\Shaders" / filePath;

			std::ifstream file(filePath, std::ios::binary);
			if (!file.is_open()) {
				*ppData = NULL;
				*pBytes = 0;
				return E_FAIL;
			}

			file.seekg(0, std::ios::end);
			UINT size = static_cast<UINT>(file.tellg());
			file.seekg(0, std::ios::beg);

			char* data = new char[size];
			if (!file.read(data, size)) {
				delete[] data;
				*ppData = NULL;
				*pBytes = 0;
				return E_FAIL;
			}
			*ppData = data;
			*pBytes = size;
			return S_OK;
		}

		HRESULT Close(LPCVOID pData) override
		{
			delete[] static_cast<const char*>(pData);
			return S_OK;
		}
	};
	/**
	 * @brief Look up the matching SRV for a given render target view.
	 * @param a_rtv The render target view to look up.
	 * @return The corresponding shader resource view, or nullptr if not found.
	 */
	ID3D11ShaderResourceView* GetSRVFromRTV(ID3D11RenderTargetView* a_rtv);

	/**
	 * @brief Look up the matching RTV for a given shader resource view.
	 * @param a_srv The shader resource view to look up.
	 * @return The corresponding render target view, or nullptr if not found.
	 */
	ID3D11RenderTargetView* GetRTVFromSRV(ID3D11ShaderResourceView* a_srv);

	/**
	 * @brief Get the Skyrim render target name associated with an SRV.
	 * @param a_srv The shader resource view to identify.
	 * @return The render target enum name, or "NONE" if not found.
	 */
	std::string GetNameFromSRV(ID3D11ShaderResourceView* a_srv);

	/**
	 * @brief Get the Skyrim render target name associated with an RTV.
	 * @param a_rtv The render target view to identify.
	 * @return The render target enum name, or "NONE" if not found.
	 */
	std::string GetNameFromRTV(ID3D11RenderTargetView* a_rtv);

	/** @brief A format in words for logs: "BC1_UNORM_SRGB", or "format <n>" for one without a name. */
	std::string FormatName(DXGI_FORMAT a_format);

	/** @brief WKPDID_D3DDebugObjectName, the private-data GUID SetResourceName names objects with. */
	extern GUID WKPDID_D3DDebugObjectNameT;

	/**
	 * @brief Set a debug name on a D3D11 resource for RenderDoc debuggability.
	 * @param Resource The D3D11 device child to name.
	 * @param Format A printf-style format string for the name.
	 */
	void SetResourceName(ID3D11DeviceChild* Resource, const char* Format, ...);

	/**
	 * @brief Names a D3D11 object unless it already has a name. Callers serialise writes to one object themselves.
	 * @param a_resource The D3D11 device child to name; null does nothing.
	 * @param a_name The name.
	 */
	void SetResourceNameIfUnnamed(ID3D11DeviceChild* a_resource, std::string_view a_name);

	/** @brief a_value / a_divisor rounded up: the groups a dispatch needs to cover a_value threads. */
	template <class T, class U>
	constexpr auto DivideRoundUp(T a_value, U a_divisor)
	{
		return (a_value + a_divisor - 1) / a_divisor;
	}


	/**
	 * @brief Mip count for a texture of the given size, capped at a_maxMips.
	 * D3D11 allows at most floor(log2(largest side)) + 1 levels, and minimizing shrinks the engine's targets to 8x8.
	 * @return At least 1, since a count of 0 would request a full chain.
	 */
	constexpr uint32_t MipChainLength(uint32_t a_width, uint32_t a_height, uint32_t a_maxMips)
	{
		return std::max(1u, std::min(a_maxMips, static_cast<uint32_t>(std::bit_width(std::max(a_width, a_height)))));
	}

	/**
	 * @brief Holds the engine's renderer lock, which guards the immediate context, for its scope.
	 * Never take it in a hook an engine job thread can reach (Present, movie draw): the render thread holds it
	 * while waiting on those jobs, so blocking there deadlocks.
	 */
	class RendererLock
	{
	public:
		explicit RendererLock(RE::BSGraphics::Renderer& renderer) :
			renderer(renderer) { renderer.Lock(); }
		~RendererLock() { renderer.Unlock(); }
		RendererLock(const RendererLock&) = delete;
		RendererLock& operator=(const RendererLock&) = delete;

	private:
		RE::BSGraphics::Renderer& renderer;
	};

	/**
	 * @brief The defines CompileShader adds to every build after the caller's: State's shader defines, then each loaded feature's
	 * common defines that neither the caller (a_explicit) nor an earlier entry already names. An ORG build of a D3D11 shader adds the
	 * same, so both see one permutation.
	 */
	std::vector<std::pair<std::string, std::string>> GetCommonShaderDefines(std::span<const std::string_view> a_explicit = {});

	/**
	 * @brief Compile an HLSL shader from file and create the appropriate D3D11 shader object.
	 * @param FilePath Path to the HLSL source file.
	 * @param Defines Preprocessor macro name/value pairs to pass to the compiler.
	 * @param ProgramType Shader model target (e.g. "ps_5_0", "vs_5_0", "cs_5_0").
	 * @param Program Entry point function name (defaults to "main").
	 * @param OutBlob When non-null, receives the compiled bytecode (caller owns the reference).
	 * @return The compiled shader object, or nullptr on failure. A failed compile is not retried until ClearShaderCompileFailures().
	 */
	ID3D11DeviceChild* CompileShader(const wchar_t* FilePath, const std::vector<std::pair<const char*, const char*>>& Defines, const char* ProgramType, const char* Program = "main", ID3DBlob** OutBlob = nullptr);

	/**
	 * @brief Allow previously failed CompileShader requests to compile again.
	 */
	void ClearShaderCompileFailures();

	/** @brief Counts ClearShaderCompileFailures calls; a change means failed compiles may now succeed. */
	std::uint64_t GetShaderCompileFailureGeneration();


	/**
	 * @brief Apply an alpha-blended highlight tint to a texture via CPU staging copy.
	 * @param texture The texture to tint.
	 * @param isHighlighted When false the function is a no-op.
	 * @param highlightColor RGBA colour to blend, each component in [0, 1].
	 */
	void ApplyHighlightTintToTexture(ID3D11Texture2D* texture, bool isHighlighted, const std::array<float, 4>& highlightColor = { 1.0f, 0.5f, 0.0f, 0.3f });

	/**
	 * @brief Create an RGBA overlay texture and its render target view.
	 * @param device The D3D11 device to use.
	 * @param width Texture width in pixels.
	 * @param height Texture height in pixels.
	 * @param outTex Receives the created texture.
	 * @param outRTV Receives the created render target view.
	 * @return S_OK on success, or an error HRESULT.
	 */
	HRESULT CreateOverlayTextureAndRTV(ID3D11Device* device, int width, int height, ID3D11Texture2D** outTex, ID3D11RenderTargetView** outRTV);

	/**
	 * @brief Save a GPU texture to a DDS file on disk.
	 * @param device The D3D11 device.
	 * @param context The immediate device context used for staging.
	 * @param path Destination file path (parent directories are created if needed).
	 * @param tex The texture to save.
	 * @return S_OK on success, or an error HRESULT.
	 */
	HRESULT SaveTextureToFile(ID3D11Device* device, ID3D11DeviceContext* context, const std::filesystem::path& path, ID3D11Texture2D* tex);

	/**
	 * @brief Save a CPU image to a DDS file on disk, through a temporary file and a rename.
	 * @param path Destination file path (parent directories are created if needed).
	 * @param image The image to save, with all its mips and array slices.
	 * @return S_OK on success, or an error HRESULT.
	 */
	HRESULT SaveImageToFile(const std::filesystem::path& path, const DirectX::ScratchImage& image);

	/**
	 * @brief Load a DDS texture from disk and create a texture with its SRV.
	 * @param device The D3D11 device.
	 * @param path Path to the DDS file.
	 * @param outTex Receives the loaded texture.
	 * @param outSRV Receives the shader resource view for the texture.
	 * @return S_OK on success, or an error HRESULT.
	 */
	HRESULT LoadTextureFromFile(ID3D11Device* device, const std::filesystem::path& path, ID3D11Texture2D** outTex, ID3D11ShaderResourceView** outSRV);

	/**
	 * @brief Get the current scene depth SRV, preferring terrain-blended depth when active.
	 *
	 * The caller does NOT own the returned pointer.
	 *
	 * Returns prepass depth until Deferred::DeferredPasses copies the finished opaque
	 * depth, and that final depth (R24_UNORM_X8) for the rest of the frame.
	 *
	 * @param prefer16bit Before the final depth is available: when false (default) returns
	 *        R32_FLOAT for compute shaders doing arithmetic on depth; when true returns
	 *        R16_UNORM for pixel shaders via slot 17 / SharedData::GetDepth. Ignored after.
	 * @return The depth SRV, or nullptr if unavailable.
	 */
	ID3D11ShaderResourceView* GetCurrentSceneDepthSRV(bool prefer16bit = false);

	/** @brief Release a raw D3D11 COM pointer if non-null, then null it. */
	template <typename T>
	inline void SafeRelease(T*& ptr)
	{
		if (ptr) {
			ptr->Release();
			ptr = nullptr;
		}
	}

	/** @brief SafeRelease every element of a fixed-size array of raw D3D11 COM pointers. */
	template <typename T, size_t N>
	inline void SafeReleaseArray(T* (&arr)[N])
	{
		for (size_t i = 0; i < N; ++i)
			SafeRelease(arr[i]);
	}

	/**
	 * @brief RAII guard that snapshots the D3D11 pipeline state a fullscreen
	 * draw pass clobbers and restores+Releases it on scope exit.
	 *
	 * Covers OM (RTV/DSV, blend, depth-stencil), RS (state, viewports),
	 * the VS/PS/GS/HS/DS shaders, IA (input layout, vertex/index buffers,
	 * topology), PS samplers, PS SRVs t0..t15, and all PS and VS constant buffers b0..b13
	 * (with their firstConstant/numConstants windows when ID3D11DeviceContext1 is available).
	 * The destructor nulls the saved PS SRV range before restoring to break any SRV-vs-RTV
	 * hazard left by the wrapped pass. Construct it, set up + issue the pass,
	 * then let it go out of scope.
	 */
	struct FullscreenPassScope
	{
		explicit FullscreenPassScope(ID3D11DeviceContext* a_context);
		~FullscreenPassScope();
		FullscreenPassScope(const FullscreenPassScope&) = delete;
		FullscreenPassScope& operator=(const FullscreenPassScope&) = delete;

	private:
		ID3D11DeviceContext* ctx = nullptr;
		ID3D11RenderTargetView* savedRTV[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
		ID3D11DepthStencilView* savedDSV = nullptr;
		UINT numVP = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
		D3D11_VIEWPORT savedVP[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
		ID3D11BlendState* savedBlend = nullptr;
		FLOAT savedBlendFactor[4] = {};
		UINT savedSampleMask = 0;
		ID3D11DepthStencilState* savedDSState = nullptr;
		UINT savedStencilRef = 0;
		ID3D11VertexShader* savedVS = nullptr;
		ID3D11PixelShader* savedPS = nullptr;
		ID3D11GeometryShader* savedGS = nullptr;
		ID3D11HullShader* savedHS = nullptr;
		ID3D11DomainShader* savedDS = nullptr;
		ID3D11RasterizerState* savedRS = nullptr;
		static constexpr UINT kPSSRVCount = 16;
		static constexpr UINT kCBCount = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;
		ID3D11SamplerState* savedPSSamplers[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT] = {};
		ID3D11ShaderResourceView* savedPSSRVs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
		ID3D11Buffer* savedPSCBs[kCBCount] = {};
		ID3D11Buffer* savedVSCBs[kCBCount] = {};
		UINT psFirstConstant[kCBCount] = {};
		UINT psNumConstants[kCBCount] = {};
		UINT vsFirstConstant[kCBCount] = {};
		UINT vsNumConstants[kCBCount] = {};
		ID3D11DeviceContext1* ctx1 = nullptr;
		ID3D11InputLayout* savedIL = nullptr;
		ID3D11Buffer* savedVB[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
		UINT savedVBStride[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
		UINT savedVBOffset[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
		ID3D11Buffer* savedIB = nullptr;
		DXGI_FORMAT savedIBFormat = DXGI_FORMAT_UNKNOWN;
		UINT savedIBOffset = 0;
		D3D11_PRIMITIVE_TOPOLOGY savedTopology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
	};
}  // namespace Util
