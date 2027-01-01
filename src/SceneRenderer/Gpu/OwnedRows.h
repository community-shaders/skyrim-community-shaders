#pragma once

// A descriptor index in GPU-visible bytes must live as long as those bytes. The upload classes keep each row's owners with its content.

#include "EnginePorts/Textures/GpuTextures.h"

#include <ORGModuleServices/OwnedRows.h>

namespace SceneRenderer
{
	using DescriptorIndex = org::services::DescriptorIndex;
	template <class Row>
	using OwnedRow = org::services::OwnedRow<Row, DCLF::GpuTextures::Binding>;
}
