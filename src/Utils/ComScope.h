#pragma once

#include <objbase.h>

namespace Util
{
	/** @brief COM on this thread while it lives, for WIC. A thread already in another apartment keeps it. */
	class ComScope
	{
	public:
		ComScope() :
			result(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
		~ComScope()
		{
			if (SUCCEEDED(result))
				CoUninitialize();
		}
		ComScope(const ComScope&) = delete;
		ComScope& operator=(const ComScope&) = delete;

	private:
		HRESULT result;
	};
}
