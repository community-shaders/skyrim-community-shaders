#include "Serialization.h"

namespace Serialization
{
	namespace
	{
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

	void Install()
	{
		if (handlers.empty())
			return;
		// Keep the standalone co-save namespace for migration. Never claim it
		// alongside the standalone plugin, even if another feature registers.
		constexpr uint32_t legacyID = 0x504D4B31;
		auto* serialization = SKSE::GetSerializationInterface();
		if (!serialization || GetModuleHandleW(L"PBRMakeup.dll"))
			return;
		serialization->SetUniqueID(legacyID);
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
