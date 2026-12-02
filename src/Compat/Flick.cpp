#include "Compat/Flick.h"

#include "Compat/Compat.h"

namespace Compat::Flick
{
	std::string_view NativeBlocker()
	{
		if (!IsLoaded(Mod::Flick))
			return {};
		return "FLICK draws its ImGui menus with D3D11 on the game's device. In native mode those draws fail and FLICK's next ImGui "
			   "frame crashes. Disable FLICK (FUCK.dll) for native mode";
	}
}
