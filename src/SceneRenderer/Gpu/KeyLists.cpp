#include "SceneRenderer/Gpu/KeyLists.h"

#include "RenderGraph/Async/Lanes.h"
#include "Utils/FileRename.h"
#include "Utils/SharedShaderStore.h"

namespace SceneRenderer
{
	org::services::KeyList& MakeKeyList(std::wstring_view a_file, std::string a_label, std::string a_version)
	{
		org::services::KeyList::Desc desc;
		desc.path = ::Util::ShaderStoreFolder() / a_file;
		desc.version = std::move(a_version);
		desc.limitPerTag = kMaxKeysPerTag;
		desc.rename = ::Util::RenameSerialized;
		// Keys come in bursts after a load, so a save waits for the rest. It writes a file: the blocking lane.
		desc.saveSoon = [](std::function<void()> a_save) {
			return ::RenderGraph::Frame::DetachAfter(std::chrono::seconds(2), ::RenderGraph::Frame::Executor::Streaming, "DCLF key list save", std::move(a_save));
		};
		desc.log = [label = std::move(a_label)](const std::string& a_text, bool a_warning) {
			if (a_warning)
				logger::warn("[DCLF] {}: {}", label, a_text);
			else
				logger::info("[DCLF] {}: {}", label, a_text);
		};
		return *new org::services::KeyList(std::move(desc));
	}

	org::services::KeyLines ShippedKeys(std::wstring_view a_file, std::string_view a_label, std::string_view a_version)
	{
		const auto path = ::Util::ShippedCacheFolder() / a_file;
		std::error_code ec;
		if (!std::filesystem::exists(path, ec))
			return {};
		auto file = org::services::ReadKeyFile(path, a_version, kMaxKeysPerTag);
		if (file.otherVersion)
			logger::warn("[DCLF] {}: written for other keys, so it is not read; this build's first line is \"{}\"", a_label, a_version);
		else
			logger::info("[DCLF] {}: {} keys listed{}", a_label, file.read, file.skipped ? std::format(" ({} lines skipped)", file.skipped) : std::string());
		return std::move(file.keys);
	}
}
