#include "StreamReleaseFix.h"

namespace
{
	struct Destroy
	{
		static void thunk(RE::BSResourceNiBinaryStream* a_stream)
		{
			func(a_stream);
			// Plain memory by now: assigning the smart pointer would release the stream again.
			*reinterpret_cast<void**>(std::addressof(a_stream->stream)) = nullptr;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

EngineFix::Result StreamReleaseFix::Install()
{
	stl::detour_thunk<Destroy>(REL::RelocationID(69638, 71016));
	return Detoured<Destroy>() ? Result::Applied : Refuse("the file stream's destructor could not be hooked");
}
