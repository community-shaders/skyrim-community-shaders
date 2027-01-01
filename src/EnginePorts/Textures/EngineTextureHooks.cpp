#include "EnginePorts/Textures/EngineTextures.h"
#include "EnginePorts/Textures/ReadableFormat.h"

#include "TextureStreaming/Streamer.h"

#include <DirectXTex.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <format>
#include <string>

// The engine's texture creators. Each returns the engine's BSGraphics::Texture block around Create's objects, or calls the engine's
// function when Create declines.
namespace RenderGraph::Engine::Textures
{
	namespace
	{
		thread_local const std::string* t_loading = nullptr;

		std::string StreamName(RE::NiBinaryStream* a_stream)
		{
			if (!a_stream || *reinterpret_cast<std::uintptr_t*>(a_stream) != RE::VTABLE_BSResourceNiBinaryStream[0].address())
				return {};
			auto* stream = static_cast<RE::BSResourceNiBinaryStream*>(a_stream)->stream.get();
			RE::BSFixedString name;
			if (!stream || !stream->DoGetName(name) || !name.c_str())
				return {};
			return name.c_str();
		}

		/**
		 * @brief The engine's block (0x28 bytes: texture +0x00, view +0x10, refcount +0x20) around what Create makes, or null. From the engine's
		 * heap, which its release (SE 75527, AE 77322) frees.
		 */
		RE::BSGraphics::Texture* MakeBlock(const CreateInfo& a_info)
		{
			Created created;
			if (!Create(a_info, created))
				return nullptr;
			auto* block = static_cast<RE::BSGraphics::Texture*>(RE::malloc(0x28));
			if (!block)
				return nullptr;
			std::memset(static_cast<void*>(block), 0, 0x28);
			block->texture = REX::W32::AsW32(static_cast<ID3D11Texture2D*>(created.texture.detach()));
			block->resourceView = REX::W32::AsW32(created.view.detach());
			return block;
		}

		/** @brief The DDS loader (SE 75721, AE 77533). The renderer's load and EngineFixes' replacement of it both end here. */
		struct LoadDDS
		{
			static HRESULT thunk(ID3D11Device* a_device, RE::NiBinaryStream* a_stream, RE::BSGraphics::Texture** a_out, void* a_header, std::uint32_t a_arg5,
				std::uint32_t a_arg6)
			{
				const std::string name = StreamName(a_stream);
				if (auto* shell = a_out ? TextureStreaming::LoadShell(a_stream, a_header, name, a_device && a_arg5 == 0 && a_arg6 == 0) : nullptr) {
					*a_out = shell;
					return S_OK;
				}
				const auto* outer = std::exchange(t_loading, &name);
				const auto result = func(a_device, a_stream, a_out, a_header, a_arg5, a_arg6);
				t_loading = outer;
				TextureStreaming::EngineLoaded(name, result, a_out ? *a_out : nullptr);
				return result;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		 * @brief SE 75724, AE 77538. Loader threads, no lock. 1D textures stay the engine's. No game shader reads a file as an array, so of an
		 * array file only the first slice is made, and of a cube array the first cube, which is what D3D11 reads for a 2D or cube slot.
		 */
		struct CreateD3DResources
		{
			static HRESULT thunk(ID3D11Device* a_device, std::uint32_t a_dimension, std::uint32_t a_width, std::uint32_t a_height, std::uint32_t a_depth,
				std::uint32_t a_mips, std::uint64_t a_arraySize, DXGI_FORMAT a_format, bool a_cube, const D3D11_SUBRESOURCE_DATA* a_data,
				RE::BSGraphics::Texture** a_out)
			{
				if (a_dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D)
					a_arraySize = (std::min)(a_arraySize, a_cube ? std::uint64_t{ 6 } : std::uint64_t{ 1 });
				if (a_device && a_data && a_out &&
					(a_dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D || a_dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D)) {
					CreateInfo info;
					info.writtenOnce = true;
					info.convert = IsPackedFormat(a_format);  // the engine's own path takes the others
					info.dimension = static_cast<D3D11_RESOURCE_DIMENSION>(a_dimension);
					info.width = a_width;
					info.height = a_height;
					info.mips = a_mips;
					info.format = a_format;
					info.initialData = a_data;
					info.srv.Format = a_format;
					if (info.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
						info.depthOrArraySize = a_depth;
						info.srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
						info.srv.Texture3D = { 0, a_mips };
					} else {
						// a_data has the first slice's mips first.
						info.depthOrArraySize = static_cast<UINT>(a_arraySize);
						if (a_cube) {
							info.miscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;
							info.srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
							info.srv.TextureCube = { 0, a_mips };
						} else {
							info.srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
							info.srv.Texture2D = { 0, a_mips };
						}
					}
					info.name = t_loading && !t_loading->empty() ? "Engine::" + *t_loading : std::format("Engine::Texture {}x{}", a_width, a_height);
					if (auto* block = MakeBlock(info)) {
						*a_out = block;
						return S_OK;
					}
				}
				return func(a_device, a_dimension, a_width, a_height, a_depth, a_mips, a_arraySize, a_format, a_cube, a_data, a_out);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Renderer::CreateTexture2D (SE 75511, AE 77303). DYNAMIC (Bink, mapped every frame) and STAGING stay the engine's. */
		struct CreateTexture2D
		{
			static RE::BSGraphics::Texture* thunk(RE::BSGraphics::Renderer* a_renderer, std::uint32_t a_width, std::uint32_t a_height, const void* a_data,
				D3D11_USAGE a_usage, DXGI_FORMAT a_format, bool a_uav)
			{
				if (a_usage == D3D11_USAGE_DEFAULT) {
					std::size_t rowPitch = 0, slicePitch = 0;
					if (SUCCEEDED(DirectX::ComputePitch(a_format, a_width, a_height, rowPitch, slicePitch))) {
						const D3D11_SUBRESOURCE_DATA data{ a_data, static_cast<UINT>(rowPitch), static_cast<UINT>(slicePitch) };
						CreateInfo info;
						info.width = a_width;
						info.height = a_height;
						info.format = a_format;
						info.bindFlags = UINT(D3D11_BIND_SHADER_RESOURCE) | (a_uav ? UINT(D3D11_BIND_UNORDERED_ACCESS) : 0u);
						info.initialData = a_data ? &data : nullptr;
						info.srv.Format = a_format;
						info.srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
						info.srv.Texture2D = { 0, 1 };
						info.name = std::format("Engine::Texture2D {}x{}", a_width, a_height);
						if (auto* block = MakeBlock(info)) {
							// As the engine fills it: height at +0x18, width at +0x1A, then 1, the format's low byte, 0, and one reference.
							auto* bytes = reinterpret_cast<std::uint8_t*>(block);
							*reinterpret_cast<std::uint16_t*>(bytes + 0x18) = static_cast<std::uint16_t>(a_height);
							*reinterpret_cast<std::uint16_t*>(bytes + 0x1A) = static_cast<std::uint16_t>(a_width);
							bytes[0x1C] = 1;
							bytes[0x1D] = static_cast<std::uint8_t>(a_format);
							*reinterpret_cast<std::uint32_t*>(bytes + 0x20) = 1;
							return block;
						}
					}
				}
				return func(a_renderer, a_width, a_height, a_data, a_usage, a_format, a_uav);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief The part that an archive's registration reads. */
		struct ArchiveDirectory
		{
			struct Folder
			{
				std::uint64_t hash;
				std::uint32_t files;
				std::uint32_t pad;
				void* entries;
			};
			static_assert(sizeof(Folder) == 0x18);

			std::uint32_t tag;      // 00
			std::uint32_t version;  // 04
			std::uint32_t size;     // 08
			std::uint32_t flags;    // 0C
			std::uint32_t folders;  // 10
			std::uint8_t pad14[0x14];
			const Folder* folder;  // 28
			std::uint8_t pad30[0x18];
			const char* folderNames;  // 48 - one after another, zero-terminated
			const char* fileNames;    // 50 - the same
		};
		static_assert(offsetof(ArchiveDirectory, folder) == 0x28);
		static_assert(offsetof(ArchiveDirectory, folderNames) == 0x48);

		/** @brief Whether an archive holds a texture, and every path in it fits the buffer the engine builds names in. */
		bool HasNamedTextures(const ArchiveDirectory& a_directory)
		{
			constexpr std::size_t kEnginePath = 0x103;
			if (!a_directory.folder || !a_directory.folderNames || !a_directory.fileNames)
				return false;
			bool textures = false;
			const char* file = a_directory.fileNames;
			const char* folder = a_directory.folderNames;
			for (std::uint32_t i = 0; i < a_directory.folders; ++i) {
				const auto folderLength = std::strlen(folder);
				for (std::uint32_t j = 0; j < a_directory.folder[i].files; ++j) {
					const auto length = std::strlen(file);
					if (folderLength + 1 + length >= kEnginePath)
						return false;
					textures = textures || (length > 4 && _stricmp(file + length - 4, ".dds") == 0);
					file += length + 1;
				}
				folder += folderLength + 1;
			}
			return textures;
		}

		/**
		 * @brief SE 68391, AE 69752. The engine keeps the file names of few archives. The streams of the others, most mods' archives, have no
		 * name, and a texture without one can't stream: its windows are read by path.
		 */
		struct RegisterArchive
		{
			static void thunk(void* a_archive, void* a_files, ArchiveDirectory* a_directory, bool a_insert)
			{
				constexpr std::uint32_t kKeepNames = 0x10;
				if (a_directory && !(a_directory->flags & kKeepNames) && HasNamedTextures(*a_directory))
					a_directory->flags |= kKeepNames;
				func(a_archive, a_files, a_directory, a_insert);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void InstallHooks()
	{
		stl::detour_thunk<RegisterArchive>(REL::RelocationID(68391, 69752));
		stl::detour_thunk<LoadDDS>(REL::RelocationID(75721, 77533));
		stl::detour_thunk<CreateD3DResources>(REL::RelocationID(75724, 77538));
		stl::detour_thunk<CreateTexture2D>(REL::RelocationID(75511, 77303));
		if (TextureStreaming::Enabled())
			logger::info("[TextureStreaming] On");
		logger::info("[ORG] engine textures: on; file and DEFAULT textures are made on render graph images");
	}
}
