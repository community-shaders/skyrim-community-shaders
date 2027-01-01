#pragma once

#include "SceneRenderer/Api/EngineEvents.h"

#include <cstdint>

namespace RE
{
	class NiAVObject;
}

namespace SceneRenderer::Extensions
{
	// Reports a feature's own store to a_node's fields. Call on the storing thread after the store. Null is ignored.
	void PushNodeUpdate(const RE::NiAVObject* a_node, std::uint32_t a_fields);
}
