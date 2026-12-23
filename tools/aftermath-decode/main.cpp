// aftermath-decode: decodes a Nsight Aftermath GPU crash dump (.nv-gpudmp) written by Community Shaders
// (src/Aftermath.cpp) into a readable summary and the SDK's full JSON.
//
//   aftermath-decode <dump.nv-gpudmp> [--debug-info <dir>] [--spirv <dir>] [--lowered <dir>] [--json <out.json>]
//
// The summary names the device status, the page fault (the faulting GPU virtual address, its access and
// client, and the resources the fault touched), the shaders active at the fault, and the last event
// markers per context (DXVK's checkpoints and ORG's, which Aftermath.cpp resolves to their labels as the
// dump is written). The shader debug info Aftermath.cpp writes next to a dump
// (gpu-crash-<stamp>-shader-<identifier>.nvdbg) is looked up by its identifier in the dump's folder, or
// in --debug-info. The JSON (by default <dump>.json) holds everything the SDK can decode.
//
// --spirv names ORGModuleServices' shader cache (Data/ShaderCacheORG/v3, in MO2's overwrite folder): the
// SPIR-V of every shader DCLF compiled. It is opened read-only through the store, so a running game keeps
// it. The decoder hands the SDK the binary whose Aftermath hash an active shader carries, so the JSON maps
// the faulting warps to SPIR-V, and to HLSL lines when the shader was built with CS_DCLF_SHADER_DEBUG=1.
// Hashing the cache is slow, so the hashes are kept in <dir>/aftermath-hashes.txt, keyed by compile key:
// an artifact's key names its contents, so a key's hash never changes.
//
// --lowered names a folder BasicRHI wrote with BASICRHI_VK_DUMP_LOWERED=<dir>. In native mode on the descriptor buffer or
// descriptor sets binding model, BasicRHI lowers every module before vkCreateShaderModule, so the driver hashes the lowered
// module and no artifact in --spirv matches. Lowering is deterministic: a run of the same build on the same GPU and binding
// model writes the same modules, even one that does not crash. The decoder prints the module an active shader is, its entry
// point and the names in it (a cbuffer's or a resource's name usually says which shader it is), and the store artifact
// its input module is when --spirv is also given.
//
// The dump carries the fault address, resources and warp PCs only when DXVK created the device with
// the NVIDIA diagnostics config: DXVK_DEBUG=hang plus DXVK_AFTERMATH_RESOURCE_TRACKING=1,
// DXVK_AFTERMATH_SHADER_DEBUG_INFO=1 and DXVK_AFTERMATH_SHADER_ERROR_REPORTING=1
// (extern/dxvk/src/dxvk/dxvk_adapter.cpp).

// The SDK declares its SPIR-V types only beside Vulkan's header; they need nothing from it.
#define VULKAN_H_ 1
#include <GFSDK_Aftermath.h>
#include <GFSDK_Aftermath_Defines.h>
#include <GFSDK_Aftermath_GpuCrashDump.h>
#include <GFSDK_Aftermath_GpuCrashDumpDecoding.h>

#include <ORGModuleServices/ShaderStore.h>

#include <cctype>
#include <cstring>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <algorithm>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace
{
	namespace fs = std::filesystem;

	std::vector<char> ReadFile(const fs::path& a_path)
	{
		std::ifstream in(a_path, std::ios::binary);
		return in ? std::vector<char>(std::istreambuf_iterator<char>(in), {}) : std::vector<char>{};
	}

	/** @brief The Aftermath hash of a SPIR-V module, or nullopt when the bytes are not one. */
	std::optional<std::uint64_t> SpirvHash(const void* a_data, std::size_t a_size)
	{
		if (a_size < 20 || *static_cast<const std::uint32_t*>(a_data) != 0x07230203u)
			return std::nullopt;
		const GFSDK_Aftermath_SpirvCode code{ a_data, static_cast<std::uint32_t>(a_size) };
		GFSDK_Aftermath_ShaderBinaryHash hash{};
		if (!GFSDK_Aftermath_SUCCEED(GFSDK_Aftermath_GetShaderHashSpirv(GFSDK_Aftermath_Version_API, &code, &hash)))
			return std::nullopt;
		return hash.hash;
	}

	/**
	 * @brief What names a SPIR-V module: its entry points, its source files (OpString, with debug info) and the names of its
	 * variables and types (OpName, which DXC writes even without debug info). Type names lose DXC's "type." prefix.
	 */
	std::string SpirvNames(const std::vector<char>& a_module)
	{
		const auto* words = reinterpret_cast<const std::uint32_t*>(a_module.data());
		const std::size_t count = a_module.size() / 4;
		std::vector<std::string> entries, files, names;
		auto text = [&](std::size_t a_at, std::size_t a_end) {
			std::string out;
			for (std::size_t w = a_at; w < a_end; ++w)
				for (int b = 0; b < 4; ++b) {
					const char c = static_cast<char>((words[w] >> (8 * b)) & 0xff);
					if (!c)
						return out;
					out += c;
				}
			return out;
		};
		auto add = [](std::vector<std::string>& a_list, std::string a_name) {
			if (!a_name.empty() && std::find(a_list.begin(), a_list.end(), a_name) == a_list.end())
				a_list.push_back(std::move(a_name));
		};
		for (std::size_t at = 5; at < count;) {
			const std::uint32_t length = words[at] >> 16, opcode = words[at] & 0xffff;
			if (!length || at + length > count)
				break;
			if (opcode == 15 && length > 3)  // OpEntryPoint: model, id, name
				add(entries, text(at + 3, at + length));
			else if (opcode == 7 && length > 2)  // OpString: id, text
				add(files, text(at + 2, at + length));
			else if (opcode == 5 && length > 2) {  // OpName: target, name
				auto name = text(at + 2, at + length);
				if (name.starts_with("type."))
					name.erase(0, 5);
				if (name != "main" && !name.starts_with("in.") && !name.starts_with("out.") && !name.starts_with("param.") && !name.starts_with("src."))
					add(names, std::move(name));
			}
			at += length;
		}
		std::string out = "entry";
		for (const auto& e : entries)
			out += " " + e;
		for (const auto& f : files)
			if (f.find('.') != std::string::npos && f.size() < 200)
				out += ", file " + f;
		out += ", names";
		std::size_t shown = 0;
		for (const auto& n : names)
			if (shown++ < 12)
				out += " " + n;
		if (names.size() > 12)
			out += " ...";
		return out;
	}

	struct Lookup
	{
		std::vector<fs::path> directories;
		std::vector<char> held;  // the SDK copies what it is given before the callback returns; kept alive regardless
		unsigned found = 0, missing = 0;
		std::unique_ptr<org::services::ShaderStore> store;
		struct Held
		{
			org::services::ShaderStoreHash key;
			std::size_t size = 0;
		};
		std::unordered_map<std::uint64_t, Held> spirv;  // Aftermath shader hash -> the artifact in the ORG cache
		std::vector<std::byte> heldSpirv;
		unsigned spirvFound = 0, spirvMissing = 0;
		// --lowered: Aftermath hash -> the lowered module's file (<n>_<entry>_<stage>.lowered.spv), and its input module's hash.
		struct Lowered
		{
			fs::path path;
			std::uint64_t inputHash = 0;
		};
		std::unordered_map<std::uint64_t, Lowered> lowered;
		std::vector<char> heldLowered;
	};

	// The store's format number for SPIR-V (extern/ORGModuleServices, docs/development/shader-cache.md).
	constexpr std::uint8_t kFormatSpirv = 1;

	// Indexes a cache directory by Aftermath shader hash, reusing the hashes of artifacts seen in an earlier run.
	void IndexSpirv(Lookup& a_lookup, const fs::path& a_directory)
	{
		const auto indexPath = a_directory / "aftermath-hashes.txt";
		std::unordered_map<std::string, std::uint64_t> known;
		{
			std::ifstream in(indexPath);
			std::string key;
			std::uint64_t hash = 0;
			while (in >> key >> std::hex >> hash >> std::dec)
				known[key] = hash;
		}
		org::services::ShaderStoreOptions options;
		options.sourceRoot = a_directory;
		options.cacheDirectory = a_directory;
		options.readOnly = true;
		options.saveInterval = std::chrono::milliseconds(0);
		a_lookup.store = std::make_unique<org::services::ShaderStore>(std::move(options));
		std::ostringstream index;
		unsigned hashed = 0, reused = 0;
		a_lookup.store->ForEachArtifact([&](const org::services::ShaderStoreHash& a_key, std::uint8_t a_format, std::span<const std::byte> a_binary) {
			if (a_format != kFormatSpirv)
				return;
			const auto name = a_key.ToHex();
			std::uint64_t hash = 0;
			if (const auto it = known.find(name); it != known.end()) {
				hash = it->second;
				++reused;
			} else {
				const GFSDK_Aftermath_SpirvCode code{ a_binary.data(), static_cast<std::uint32_t>(a_binary.size()) };
				GFSDK_Aftermath_ShaderBinaryHash shaderHash{};
				if (!GFSDK_Aftermath_SUCCEED(GFSDK_Aftermath_GetShaderHashSpirv(GFSDK_Aftermath_Version_API, &code, &shaderHash)))
					return;
				hash = shaderHash.hash;
				++hashed;
			}
			// The hash ignores debug info, so a shader's debug and release builds share one: keep the larger, the debug build.
			if (auto& held = a_lookup.spirv[hash]; held.size < a_binary.size())
				held = { a_key, a_binary.size() };
			index << name << ' ' << std::hex << hash << std::dec << '\n';
		});
		std::ofstream(indexPath) << index.str();
		std::printf("spirv: %zu shaders indexed in %s (%u hashed, %u reused)\n", a_lookup.spirv.size(), a_directory.string().c_str(), hashed, reused);
	}

	// Indexes a BASICRHI_VK_DUMP_LOWERED folder by the Aftermath hash of each lowered module, and notes its input module's hash.
	void IndexLowered(Lookup& a_lookup, const fs::path& a_directory)
	{
		unsigned modules = 0;
		std::error_code ec;
		for (const auto& entry : fs::directory_iterator(a_directory, ec)) {
			const auto name = entry.path().filename().string();
			constexpr std::string_view kSuffix = ".lowered.spv";
			if (!name.ends_with(kSuffix))
				continue;
			const auto module = ReadFile(entry.path());
			const auto hash = SpirvHash(module.data(), module.size());
			if (!hash)
				continue;
			auto input = entry.path();
			input.replace_filename(name.substr(0, name.size() - kSuffix.size()) + ".in.spv");
			const auto inputModule = ReadFile(input);
			a_lookup.lowered[*hash] = { entry.path(), SpirvHash(inputModule.data(), inputModule.size()).value_or(0) };
			++modules;
		}
		std::printf("lowered: %u modules indexed in %s\n", modules, a_directory.string().c_str());
	}

	// The SPIR-V of an active shader, by the hash the dump names: a lowered module (--lowered) first, else a store artifact.
	void GFSDK_AFTERMATH_CALL ShaderBinaryLookup(const GFSDK_Aftermath_ShaderBinaryHash* a_hash, PFN_GFSDK_Aftermath_SetData a_set, void* a_user)
	{
		auto& lookup = *static_cast<Lookup*>(a_user);
		if (const auto it = lookup.lowered.find(a_hash->hash); it != lookup.lowered.end()) {
			lookup.heldLowered = ReadFile(it->second.path);
			if (!lookup.heldLowered.empty()) {
				a_set(lookup.heldLowered.data(), static_cast<uint32_t>(lookup.heldLowered.size()));
				++lookup.spirvFound;
				return;
			}
		}
		if (const auto it = lookup.spirv.find(a_hash->hash); it != lookup.spirv.end()) {
			if (lookup.store->ReadArtifact(it->second.key, kFormatSpirv, lookup.heldSpirv)) {
				a_set(lookup.heldSpirv.data(), static_cast<uint32_t>(lookup.heldSpirv.size()));
				++lookup.spirvFound;
				std::printf("spirv: shader 0x%016llx is artifact %s\n", static_cast<unsigned long long>(a_hash->hash), it->second.key.ToHex().c_str());
				return;
			}
		}
		++lookup.spirvMissing;
	}

	// The shader debug info whose identifier the decoder asks for: a .nvdbg file whose name carries it.
	void GFSDK_AFTERMATH_CALL ShaderDebugInfoLookup(const GFSDK_Aftermath_ShaderDebugInfoIdentifier* a_identifier, PFN_GFSDK_Aftermath_SetData a_set, void* a_user)
	{
		auto& lookup = *static_cast<Lookup*>(a_user);
		char suffix[64];
		std::snprintf(suffix, sizeof(suffix), "-shader-%016llx%016llx.nvdbg", static_cast<unsigned long long>(a_identifier->id[0]),
			static_cast<unsigned long long>(a_identifier->id[1]));
		for (const auto& directory : lookup.directories) {
			std::error_code ec;
			for (const auto& entry : fs::directory_iterator(directory, ec)) {
				const auto name = entry.path().filename().string();
				if (name.size() >= std::strlen(suffix) && name.ends_with(suffix)) {
					lookup.held = ReadFile(entry.path());
					if (!lookup.held.empty()) {
						a_set(lookup.held.data(), static_cast<uint32_t>(lookup.held.size()));
						++lookup.found;
						return;
					}
				}
			}
		}
		++lookup.missing;
	}

	const char* StatusName(GFSDK_Aftermath_Device_Status a_status)
	{
		switch (a_status) {
		case GFSDK_Aftermath_Device_Status_Active:
			return "active";
		case GFSDK_Aftermath_Device_Status_Timeout:
			return "timeout (TDR)";
		case GFSDK_Aftermath_Device_Status_OutOfMemory:
			return "out of memory";
		case GFSDK_Aftermath_Device_Status_PageFault:
			return "page fault";
		case GFSDK_Aftermath_Device_Status_Stopped:
			return "stopped";
		case GFSDK_Aftermath_Device_Status_Reset:
			return "reset";
		case GFSDK_Aftermath_Device_Status_DmaFault:
			return "DMA fault";
		default:
			return "unknown";
		}
	}

	// A marker's text when it is one (a resolved label), else its bytes as hex.
	std::string MarkerText(const GFSDK_Aftermath_GpuCrashDump_EventMarkerInfo& a_marker)
	{
		const auto* data = static_cast<const char*>(a_marker.markerData);
		if (!data || !a_marker.markerDataSize)
			return "(no data)";
		std::string text(data, a_marker.markerDataSize);
		while (!text.empty() && text.back() == '\0')
			text.pop_back();
		bool printable = !text.empty();
		for (const unsigned char c : text)
			printable &= std::isprint(c) || c == '\t';
		if (printable)
			return text;
		std::string hex;
		char byte[4];
		for (std::uint32_t i = 0; i < a_marker.markerDataSize && i < 32; ++i) {
			std::snprintf(byte, sizeof(byte), "%02x", static_cast<unsigned char>(data[i]));
			hex += byte;
		}
		return "0x" + hex;
	}

	bool Ok(GFSDK_Aftermath_Result a_result, const char* a_what)
	{
		if (GFSDK_Aftermath_SUCCEED(a_result))
			return true;
		std::fprintf(stderr, "%s failed (0x%08x)\n", a_what, static_cast<unsigned>(a_result));
		return false;
	}
}

int main(int argc, char** argv)
{
	if (argc < 2) {
		std::fprintf(stderr, "usage: aftermath-decode <dump.nv-gpudmp> [--debug-info <dir>] [--spirv <dir>] [--lowered <dir>] [--json <out.json>]\n");
		return 2;
	}
	const fs::path dumpPath = argv[1];
	Lookup lookup;
	lookup.directories.push_back(dumpPath.has_parent_path() ? dumpPath.parent_path() : fs::current_path());
	fs::path jsonPath = dumpPath;
	jsonPath += ".json";
	for (int i = 2; i + 1 < argc; i += 2) {
		const std::string option = argv[i];
		if (option == "--debug-info")
			lookup.directories.insert(lookup.directories.begin(), argv[i + 1]);
		else if (option == "--spirv")
			IndexSpirv(lookup, argv[i + 1]);
		else if (option == "--lowered")
			IndexLowered(lookup, argv[i + 1]);
		else if (option == "--json")
			jsonPath = argv[i + 1];
	}

	const auto dump = ReadFile(dumpPath);
	if (dump.empty()) {
		std::fprintf(stderr, "cannot read %s\n", dumpPath.string().c_str());
		return 1;
	}
	GFSDK_Aftermath_GpuCrashDump_Decoder decoder{};
	if (!Ok(GFSDK_Aftermath_GpuCrashDump_CreateDecoder(GFSDK_Aftermath_Version_API, dump.data(), static_cast<uint32_t>(dump.size()), &decoder), "CreateDecoder"))
		return 1;

	GFSDK_Aftermath_GpuCrashDump_BaseInfo base{};
	if (Ok(GFSDK_Aftermath_GpuCrashDump_GetBaseInfo(decoder, &base), "GetBaseInfo"))
		std::printf("dump: %s, %s, pid %u\n", base.applicationName, base.creationDate, base.pid);
	GFSDK_Aftermath_GpuCrashDump_DeviceInfo device{};
	if (Ok(GFSDK_Aftermath_GpuCrashDump_GetDeviceInfo(decoder, &device), "GetDeviceInfo"))
		std::printf("device: %s%s%s\n", StatusName(device.status), device.adapterReset ? ", adapter reset" : "", device.engineReset ? ", engine reset" : "");

	GFSDK_Aftermath_GpuCrashDump_PageFaultInfo fault{};
	if (GFSDK_Aftermath_SUCCEED(GFSDK_Aftermath_GpuCrashDump_GetPageFaultInfo(decoder, &fault))) {
		std::printf("page fault: VA 0x%016llx, fault type %d, access %d, engine %d, client %d, %u resources\n", static_cast<unsigned long long>(fault.faultingGpuVA),
			static_cast<int>(fault.faultType), static_cast<int>(fault.accessType), static_cast<int>(fault.engine), static_cast<int>(fault.client), fault.resourceInfoCount);
		if (fault.resourceInfoCount) {
			std::vector<GFSDK_Aftermath_GpuCrashDump_ResourceInfo> resources(fault.resourceInfoCount);
			if (GFSDK_Aftermath_SUCCEED(GFSDK_Aftermath_GpuCrashDump_GetPageFaultResourceInfo(decoder, fault.resourceInfoCount, resources.data())))
				for (const auto& resource : resources)
					std::printf("  resource: VA 0x%016llx, %llu bytes, %ux%u, format %u, %s%s\n", static_cast<unsigned long long>(resource.gpuVa),
						static_cast<unsigned long long>(resource.size), resource.width, resource.height, static_cast<unsigned>(resource.format),
						resource.bIsBufferHeap ? "buffer heap" : (resource.bIsStaticTextureHeap ? "texture heap" : (resource.bIsRenderTargetOrDepthStencilViewHeap ? "RT/DS heap" : "resource")),
						resource.bWasDestroyed ? ", DESTROYED" : "");
		}
	} else {
		std::printf("page fault: none recorded\n");
	}

	uint32_t shaderCount = 0;
	if (GFSDK_Aftermath_SUCCEED(GFSDK_Aftermath_GpuCrashDump_GetActiveShadersInfoCount(decoder, &shaderCount)) && shaderCount) {
		std::vector<GFSDK_Aftermath_GpuCrashDump_ShaderInfo> shaders(shaderCount);
		if (GFSDK_Aftermath_SUCCEED(GFSDK_Aftermath_GpuCrashDump_GetActiveShadersInfo(decoder, shaderCount, shaders.data())))
			for (const auto& shader : shaders) {
				std::printf("active shader: hash 0x%016llx, type %d, debug info uid 0x%016llx%s\n", static_cast<unsigned long long>(shader.shaderHash),
					static_cast<int>(shader.shaderType), static_cast<unsigned long long>(shader.shaderDebugInfoUid), shader.isInternal ? " (internal)" : "");
				if (shader.isInternal)
					continue;
				if (const auto it = lookup.lowered.find(shader.shaderHash); it != lookup.lowered.end()) {
					std::printf("  lowered module: %s\n  %s\n", it->second.path.string().c_str(), SpirvNames(ReadFile(it->second.path)).c_str());
					if (const auto artifact = lookup.spirv.find(it->second.inputHash); artifact != lookup.spirv.end())
						std::printf("  input module: store artifact %s\n", artifact->second.key.ToHex().c_str());
					else if (!lookup.spirv.empty())
						std::printf("  input module: hash 0x%016llx, in no indexed store artifact\n", static_cast<unsigned long long>(it->second.inputHash));
				} else if (const auto artifact = lookup.spirv.find(shader.shaderHash); artifact != lookup.spirv.end()) {
					std::printf("  store artifact %s\n", artifact->second.key.ToHex().c_str());
				} else if (!lookup.lowered.empty() || !lookup.spirv.empty()) {
					std::printf("  no indexed module has this hash: a driver or upscaler shader, or a module from another build, GPU or binding model\n");
				}
			}
		if (lookup.lowered.empty())
			std::printf("hint: native Vulkan lowers every module before the driver sees it, so --spirv cannot name its shaders. Run the same build on the "
						"same GPU with BASICRHI_VK_DUMP_LOWERED=<dir> (no crash needed) and pass --lowered <dir>.\n");
	} else {
		std::printf("active shaders: none\n");
	}

	uint32_t markerCount = 0;
	if (GFSDK_Aftermath_SUCCEED(GFSDK_Aftermath_GpuCrashDump_GetEventMarkersInfoCount(decoder, &markerCount)) && markerCount) {
		std::vector<GFSDK_Aftermath_GpuCrashDump_EventMarkerInfo> markers(markerCount);
		if (GFSDK_Aftermath_SUCCEED(GFSDK_Aftermath_GpuCrashDump_GetEventMarkersInfo(decoder, markerCount, markers.data())))
			for (const auto& marker : markers)
				std::printf("marker: context 0x%llx (type %d, status %d): %s\n", static_cast<unsigned long long>(marker.contextId), static_cast<int>(marker.contextType),
					static_cast<int>(marker.contextStatus), MarkerText(marker).c_str());
	} else {
		std::printf("markers: none\n");
	}

	uint32_t jsonSize = 0;
	if (Ok(GFSDK_Aftermath_GpuCrashDump_GenerateJSON(decoder, GFSDK_Aftermath_GpuCrashDumpDecoderFlags_ALL_INFO, GFSDK_Aftermath_GpuCrashDumpFormatterFlags_NONE,
			   ShaderDebugInfoLookup, lookup.spirv.empty() ? nullptr : ShaderBinaryLookup, nullptr, &lookup, &jsonSize), "GenerateJSON") && jsonSize) {
		std::string json(jsonSize, '\0');
		if (Ok(GFSDK_Aftermath_GpuCrashDump_GetJSON(decoder, jsonSize, json.data()), "GetJSON")) {
			while (!json.empty() && json.back() == '\0')
				json.pop_back();
			std::ofstream(jsonPath, std::ios::binary) << json;
			std::printf("json: %s (%zu bytes; shader debug info %u found, %u missing; SPIR-V %u found, %u missing)\n", jsonPath.string().c_str(), json.size(),
				lookup.found, lookup.missing, lookup.spirvFound, lookup.spirvMissing);
		}
	}
	GFSDK_Aftermath_GpuCrashDump_DestroyDecoder(decoder);
	return 0;
}
