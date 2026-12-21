#pragma once

namespace Serialization
{
	using Interface = SKSE::SerializationInterface;
	struct Handler
	{
		uint32_t type;
		void (*save)(Interface*);
		void (*load)(Interface*, uint32_t version, uint32_t size);
		void (*revert)();
		void (*prepareSave)() = nullptr;
	};

	/// Each feature owns a stable record type within the shared Community Shaders ID.
	/// Reserve a record type during feature DataLoaded. Duplicate types are rejected.
	bool Register(Handler handler);
	/// Dispatch SKSE's pre-save message on its calling thread.
	void PrepareSave();
	/// Install the plugin-wide SKSE callbacks once all record owners are known.
	void Install();
}
