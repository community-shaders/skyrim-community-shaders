#include "Serialization.h"

namespace Serialization
{
	namespace
	{
		// "CSHD" identifies Community Shaders across all features and save versions.
		constexpr uint32_t pluginID = 0x43534844;
		std::map<uint32_t, Handler> handlers;
		void Revert(Interface*)
		{
			for (const auto& entry : handlers)
				entry.second.revert();
		}
	}

	bool Register(Handler handler)
	{
		return SKSE::GetSerializationInterface() && handlers.emplace(handler.type, handler).second;
	}

	void PrepareSave()
	{
		for (const auto& [type, handler] : handlers)
			if (handler.prepareSave)
				handler.prepareSave();
	}

	void Install()
	{
		if (handlers.empty())
			return;
		auto* serialization = SKSE::GetSerializationInterface();
		if (!serialization)
			return;
		serialization->SetUniqueID(pluginID);
		serialization->SetRevertCallback(Revert);
		serialization->SetSaveCallback([](Interface* stream) {
			for (const auto& entry : handlers)
				entry.second.save(stream);
		});
		serialization->SetLoadCallback([](Interface* stream) {
			Revert(stream);
			uint32_t type, version, size;
			while (stream->GetNextRecordInfo(type, version, size)) {
				auto it = handlers.find(type);
				if (it != handlers.end())
					it->second.load(stream, version, size);
			}
		});
	}
}
