// DCLF's D3D12 pulled builds, prepared through the dxcompiler.dll in the process.
#include "Features/DrawcallLimitFix/Core/Gpu/Pipelines/DxilStages.h"

#include "Features/DrawcallLimitFix/Core/Gpu/Pipelines/DrawPipelines.h"
#include "Features/DrawcallLimitFix/Core/Gpu/Pipelines/FrameSource.h"
#include "Features/DrawcallLimitFix/Core/Gpu/Pipelines/ShaderPrograms.h"

#include "Utils/SharedShaderStore.h"

#include <ORGModuleServices/ShaderCompiler.h>
#include <ORGModuleServices/ShaderStore.h>

#include <ankerl/unordered_dense.h>
#include <dxcapi.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <shared_mutex>
#include <string_view>
#include <vector>

namespace DCLF::DxilStages
{
	namespace
	{
		// Spelled out so no GUID definition is needed.
		constexpr GUID kClsidDxcCompiler = { 0x73e22d93, 0xe6ce, 0x47f3, { 0xb5, 0xbf, 0xf0, 0x66, 0x4f, 0x39, 0xc1, 0xb0 } };
		constexpr GUID kClsidDxcUtils = { 0x6245d6af, 0x66e0, 0x48fd, { 0x80, 0xb4, 0x4d, 0x27, 0x17, 0x96, 0x74, 0x8c } };

		// The loaded dxcompiler.dll's DxcCreateInstance, or null.
		DxcCreateInstanceProc CreateInstance()
		{
			const HMODULE dxc = ::GetModuleHandleW(L"dxcompiler.dll");
			return dxc ? reinterpret_cast<DxcCreateInstanceProc>(::GetProcAddress(dxc, "DxcCreateInstance")) : nullptr;
		}

		// One utils and one compiler per thread, because DXC's objects are not shared between threads.
		IDxcUtils* Utils()
		{
			thread_local winrt::com_ptr<IDxcUtils> utils;
			if (!utils)
				if (const auto create = CreateInstance())
					(void)create(kClsidDxcUtils, __uuidof(IDxcUtils), utils.put_void());
			return utils.get();
		}

		IDxcCompiler3* Compiler()
		{
			thread_local winrt::com_ptr<IDxcCompiler3> compiler;
			if (!compiler)
				if (const auto create = CreateInstance())
					(void)create(kClsidDxcCompiler, __uuidof(IDxcCompiler3), compiler.put_void());
			return compiler.get();
		}

		// The store's format tag of a rewritten frame source. ORG's formats are DXIL 0 and SPIR-V 1, CS's DXBC 2.
		constexpr std::uint8_t kFormatFrameSource = 3;

		/** @brief A loaded module's link time, image size and checksum from its PE header, or empty. */
		std::string ModuleIdentity(HMODULE a_module)
		{
			if (!a_module)
				return {};
			const auto* base = reinterpret_cast<const std::byte*>(a_module);
			const auto* dosHeader = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
			if (dosHeader->e_magic != IMAGE_DOS_SIGNATURE)
				return {};
			const auto* ntHeaders = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dosHeader->e_lfanew);
			if (ntHeaders->Signature != IMAGE_NT_SIGNATURE)
				return {};
			return std::format("{:08x}:{:08x}:{:08x}", ntHeaders->FileHeader.TimeDateStamp, ntHeaders->OptionalHeader.SizeOfImage, ntHeaders->OptionalHeader.CheckSum);
		}

		/**
		 * @brief What a kept frame source depends on besides its inputs: this plugin, whose FrameSource::Rewrite made it, and the
		 * DXC that preprocessed it. A new build of either makes each source once more.
		 */
		const std::string& BuildIdentity()
		{
			static const std::string identity = [] {
				HMODULE self = nullptr;
				::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&ModuleIdentity), &self);
				return ModuleIdentity(self) + "|" + ModuleIdentity(::GetModuleHandleW(L"dxcompiler.dll"));
			}();
			return identity;
		}

		/** @brief Serves DXC's includes through the store, which records each path DXC tries, including those that do not exist. */
		class StoreIncludeHandler final : public IDxcIncludeHandler
		{
		public:
			StoreIncludeHandler(IDxcUtils& a_utils, org::services::ShaderIncludeTracker& a_includes) : utils(a_utils), includes(a_includes) {}
			virtual ~StoreIncludeHandler() = default;
			// Lives on the stack for one DXC call.
			ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
			ULONG STDMETHODCALLTYPE Release() override { return 1; }
			HRESULT STDMETHODCALLTYPE QueryInterface(REFIID a_id, void** a_object) override
			{
				if (!a_object)
					return E_POINTER;
				if (a_id == __uuidof(IDxcIncludeHandler) || a_id == __uuidof(IUnknown)) {
					*a_object = static_cast<IDxcIncludeHandler*>(this);
					return S_OK;
				}
				*a_object = nullptr;
				return E_NOINTERFACE;
			}
			HRESULT STDMETHODCALLTYPE LoadSource(LPCWSTR a_fileName, IDxcBlob** a_source) override
			{
				if (!a_source)
					return E_POINTER;
				*a_source = nullptr;
				const auto* bytes = includes.Open(std::filesystem::path(a_fileName));
				if (!bytes)
					return E_FAIL;
				winrt::com_ptr<IDxcBlobEncoding> blob;
				const HRESULT result = utils.CreateBlob(bytes->data(), static_cast<UINT32>(bytes->size()), DXC_CP_UTF8, blob.put());
				if (FAILED(result))
					return result;
				*a_source = blob.detach();
				return S_OK;
			}

		private:
			IDxcUtils& utils;
			org::services::ShaderIncludeTracker& includes;
		};

		/** @brief A frame source's build in the store: DXC's preprocess, then FrameSource::Rewrite, whose text is the artifact. */
		class FrameSourceBuild final : public org::services::ShaderVariantBuild
		{
		public:
			FrameSourceBuild(const std::vector<std::wstring>& a_arguments, const FrameSource::Options& a_options) : arguments(a_arguments), options(a_options) {}

			org::services::ShaderPreprocessOutput Preprocess(const std::string* a_root, org::services::ShaderIncludeTracker& a_includes) override
			{
				org::services::ShaderPreprocessOutput output;
				auto* utils = Utils();
				auto* compiler = Compiler();
				if (!utils || !compiler || !a_root) {
					output.diagnostics = "no dxcompiler.dll in the process to preprocess the D3D12 build";
					output.transientFailure = true;
					return output;
				}
				std::vector<const wchar_t*> raw;
				raw.reserve(arguments.size());
				for (const auto& argument : arguments)
					raw.push_back(argument.c_str());
				StoreIncludeHandler includes(*utils, a_includes);
				const DxcBuffer buffer{ a_root->data(), a_root->size(), DXC_CP_UTF8 };
				winrt::com_ptr<IDxcResult> result;
				if (FAILED(compiler->Compile(&buffer, raw.data(), static_cast<UINT32>(raw.size()), &includes, __uuidof(IDxcResult), result.put_void())) || !result) {
					output.diagnostics = "DXC could not run the D3D12 build's preprocess";
					output.transientFailure = true;
					return output;
				}
				HRESULT status = S_OK;
				result->GetStatus(&status);
				winrt::com_ptr<IDxcBlobUtf8> text;
				if (FAILED(status) || FAILED(result->GetOutput(DXC_OUT_HLSL, __uuidof(IDxcBlobUtf8), text.put_void(), nullptr)) || !text || !text->GetStringLength()) {
					winrt::com_ptr<IDxcBlobUtf8> errors;
					(void)result->GetOutput(DXC_OUT_ERRORS, __uuidof(IDxcBlobUtf8), errors.put_void(), nullptr);
					if (errors && errors->GetStringLength())
						output.diagnostics = "the D3D12 build's preprocess failed: " + std::string(errors->GetStringPointer(), errors->GetStringLength());
					else {
						output.diagnostics = "the D3D12 build's preprocess failed: no diagnostics";
						output.transientFailure = true;
					}
					return output;
				}
				output.text.assign(text->GetStringPointer(), text->GetStringLength());
				output.succeeded = true;
				return output;
			}

			org::services::ShaderCompileOutput Compile(const std::string*, const org::services::ShaderPreprocessOutput& a_preprocessed, org::services::ShaderIncludeTracker&) override
			{
				org::services::ShaderCompileOutput output;
				auto rewritten = FrameSource::Rewrite(a_preprocessed.text, options);
				if (!rewritten.error.empty()) {
					output.diagnostics = "the D3D12 build's frame rewrite failed: " + rewritten.error;
					return output;
				}
				const auto* first = reinterpret_cast<const std::byte*>(rewritten.source.data());
				output.binary.assign(first, first + rewritten.source.size());
				output.succeeded = true;
				return output;
			}

		private:
			const std::vector<std::wstring>& arguments;
			const FrameSource::Options& options;
		};
	}

	ModuleKey KeyOf(std::span<const std::byte> a_module)
	{
		ModuleKey key;
		key.hash = ankerl::unordered_dense::detail::wyhash::hash(a_module.data(), a_module.size());
		key.size = a_module.size();
		if (a_module.size() >= 4 + key.digest.size())
			std::memcpy(key.digest.data(), a_module.data() + 4, key.digest.size());
		return key;
	}

	FragmentFacts Fragment(std::span<const std::byte> a_dxil)
	{
		// A pipeline build asks for its pixel stages' facts several times, and the same stages serve many pipelines.
		struct Kept
		{
			std::shared_mutex lock;
			ankerl::unordered_dense::map<ModuleKey, FragmentFacts, ModuleKeyHash> byModule;
		};
		// Never destroyed, because pipeline builds may still run while the process tears down.
		static auto* kept = new Kept;
		const auto key = KeyOf(a_dxil);
		{
			std::shared_lock lock(kept->lock);
			if (const auto found = kept->byModule.find(key); found != kept->byModule.end())
				return found->second;
		}
		const auto facts = org::services::DxilFragment(a_dxil);
		std::unique_lock lock(kept->lock);
		kept->byModule.try_emplace(key, facts);
		return facts;
	}

	bool NeedsFrameSource(const org::services::ShaderCompileRequest& a_request)
	{
		return std::ranges::any_of(a_request.defines, [](const org::services::ShaderDefine& a_define) { return a_define.name == kFrameDefine; });
	}

	bool PrepareFrameSource(org::services::ShaderCompileRequest& a_request, std::string& a_storage, std::string& a_error)
	{
		std::string source = "#include \"Common/DCLFFrameRecord.hlsli\"\n";
		source.append(reinterpret_cast<const char*>(a_request.source.data()), a_request.source.size());
		const std::wstring language = a_request.languageVersion.empty() ? std::wstring(L"2021") : a_request.languageVersion;
		std::vector<std::wstring> arguments = { L"-P", L"-E", a_request.entryPoint, L"-T", a_request.target, L"-HV", language };
		for (const auto& define : a_request.defines) {
			arguments.emplace_back(L"-D");
			arguments.push_back(define.value.empty() ? define.name : define.name + L"=" + define.value);
		}
		for (const auto& directory : a_request.includeDirectories) {
			arguments.emplace_back(L"-I");
			arguments.push_back(directory.wstring());
		}
		arguments.push_back(std::wstring(a_request.sourceName.begin(), a_request.sourceName.end()));
		FrameSource::Options options;
		options.pixel = a_request.target.starts_with(L"ps");
		options.vertexBlocks = kFramePushVS;
		options.pixelBlocks = kFramePushPS;
		options.keepFirst = kDrawPushBinding;
		options.keepLast = kFramePushBinding;
		options.shadow = std::ranges::any_of(a_request.defines, [](const org::services::ShaderDefine& a_define) { return a_define.name == kShadowFrameDefine; });
		options.boundBlocks = true;

		// The rewritten source is kept in the shader store, so a warm start skips DXC's preprocess, which costs as much as a small
		// compile. The config is what the text's rewrite depends on; the variant adds the defines, include folders and root name.
		org::services::ShaderKeyBuilder config;
		config.Add(std::string_view("dclf-frame-source")).Add(std::string_view(BuildIdentity()));
		config.Add(std::wstring_view(a_request.entryPoint)).Add(std::wstring_view(a_request.target)).Add(std::wstring_view(language));
		config.Add(static_cast<std::uint64_t>(options.pixel)).Add(static_cast<std::uint64_t>(options.vertexBlocks)).Add(static_cast<std::uint64_t>(options.pixelBlocks));
		config.Add(static_cast<std::uint64_t>(options.keepFirst)).Add(static_cast<std::uint64_t>(options.keepLast)).Add(static_cast<std::uint64_t>(options.shadow));
		config.Add(static_cast<std::uint64_t>(options.boundBlocks));
		const auto configKey = config.Finish();
		org::services::ShaderKeyBuilder variant;
		variant.Add(configKey);
		for (const auto& argument : arguments)
			variant.Add(std::wstring_view(argument));

		FrameSourceBuild build(arguments, options);
		org::services::ShaderVariantRequest request;
		request.variantKey = variant.Finish();
		request.compileConfigKey = configKey;
		// Debug builds take their line numbers from the text, which the store's shared artifacts do not keep.
		request.debug = a_request.debugInfo;
		request.format = kFormatFrameSource;
		request.rootPath = a_request.sourceName;
		request.rootBytes = std::as_bytes(std::span(source.data(), source.size()));
		request.hasRootBytes = true;
		request.build = &build;
		auto resolved = Util::SharedShaderStore()->Resolve(request);
		if (resolved.outcome == org::services::ShaderStoreOutcome::Failed) {
			a_error = resolved.diagnostics.empty() ? std::string("the D3D12 build's preprocess failed: no diagnostics") : std::move(resolved.diagnostics);
			return false;
		}
		a_storage.assign(reinterpret_cast<const char*>(resolved.binary.data()), resolved.binary.size());
		// CS_D3D12_SOURCE_DUMP=<dir> dumps the first rewritten sources to inspect offline. A comment line first names the source and its defines.
		static const std::string dumpDirectory = [] {
			char value[MAX_PATH]{};
			const DWORD length = ::GetEnvironmentVariableA("CS_D3D12_SOURCE_DUMP", value, sizeof(value));
			return length && length < sizeof(value) ? std::string(value) : std::string{};
		}();
		if (!dumpDirectory.empty()) {
			static std::atomic<std::uint32_t> dumped = 0;
			const auto index = dumped.fetch_add(1);
			if (index < 512) {
				std::error_code error;
				std::filesystem::create_directories(dumpDirectory, error);
				const auto narrow = [](const std::wstring& a_text) {
					std::string text;
					for (const wchar_t c : a_text)
						text += static_cast<char>(c);
					return text;
				};
				std::string header = "// " + std::string(a_request.sourceName) + " defines:";
				for (const auto& define : a_request.defines)
					header += " " + narrow(define.name) + (define.value.empty() ? "" : "=" + narrow(define.value));
				const std::string stem = std::filesystem::path(a_request.sourceName).stem().string();
				std::ofstream(std::filesystem::path(dumpDirectory) / std::format("{:03}_{}_{}.hlsl", index, stem, options.pixel ? "ps" : "vs"), std::ios::binary) << header << "\n" << a_storage;
			}
		}
		// Includes and defines are resolved, so the compile reads this text alone. Its #line directives name the files.
		a_request.source = std::as_bytes(std::span(a_storage.data(), a_storage.size()));
		return true;
	}
}
