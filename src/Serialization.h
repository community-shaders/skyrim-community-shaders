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
	};

	/// Reserve a record type during feature DataLoaded. Duplicate types are rejected.
	bool Register(Handler handler);
	/// Install the plugin-wide SKSE callbacks once all record owners are known.
	void Install();
}
