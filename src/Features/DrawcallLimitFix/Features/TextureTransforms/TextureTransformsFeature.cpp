#include "Features/DrawcallLimitFix/Features/TextureTransforms/TextureTransforms.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::TextureTransforms
{
	namespace
	{
		void Install(Api::InstallContext& a_context)
		{
			RegisterRows(a_context);
			RegisterProduct(a_context);
		}
	}

	Api::Feature Feature()
	{
		return { "texture-transforms", &Install };
	}
}
