#pragma once

/** @brief The game runtimes CS's engine patches (job lists, the simulation lane, the Havok split, engine call sites) are written for. */
namespace Util::Runtime
{
	/** @brief Whether this is AE 1.6.1170 or SE 1.5.97 (not VR): the runtimes whose engine code CS's patches were checked against. */
	inline bool Checked() noexcept
	{
		static const bool checked = [] {
			if (REL::Module::IsVR())
				return false;
			const auto version = REL::Module::get().version();
			return version == REL::Version(1, 6, 1170, 0) || version == REL::Version(1, 5, 97, 0);
		}();
		return checked;
	}
}
