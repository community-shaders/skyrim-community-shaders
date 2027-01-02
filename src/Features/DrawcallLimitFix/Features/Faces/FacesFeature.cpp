#include "Features/DrawcallLimitFix/Features/Faces/FaceSnapshots.h"
#include "Features/DrawcallLimitFix/Features/Faces/Faces.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Faces
{
	namespace
	{
		void Install(Api::InstallContext& a_context)
		{
			FaceSnapshots::Get().Install();
			// Every frame, because the record follows the head's snapshot.
			for (const auto type : { RE::BSGeometry::Type::kDynamicTriShape, RE::BSGeometry::Type::kDynamicLines })
				a_context.RegisterGeometryType({ .geometryType = static_cast<std::uint8_t>(type),
					.entry = { .entryClass = Api::EntryClass::DynamicShape, .parentKind = Api::kMirroredKindNode, .perFrame = true, .holdsParent = true } });
			RegisterShapes(a_context);
			// Set up first among the scene resources, whatever the list order.
			RegisterPositions(a_context);
		}
	}

	Api::Feature Feature()
	{
		return { .name = "faces", .install = &Install, .preflight = &FaceSnapshots::Preflight };
	}
}
