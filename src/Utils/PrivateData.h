#pragma once

#include <d3d11.h>
#include <winrt/base.h>

#include <atomic>
#include <utility>

namespace Util
{
	/**
	 * @brief A value held as a D3D11 object's private data. It ends when the object does or another takes its place, on the thread that lets go
	 * last, so T's destructor can report that the object is gone.
	 */
	template <class T>
	class PrivateData final : public IUnknown
	{
	public:
		template <class... Args>
		static winrt::com_ptr<PrivateData> Make(Args&&... a_args)
		{
			winrt::com_ptr<PrivateData> made;
			made.attach(new PrivateData(std::forward<Args>(a_args)...));
			return made;
		}

		HRESULT Attach(ID3D11DeviceChild* a_object, const GUID& a_guid) { return a_object->SetPrivateDataInterface(a_guid, this); }

		/** @brief Null when a_object has none. a_guid must be used with this T only. */
		static winrt::com_ptr<PrivateData> Of(ID3D11DeviceChild* a_object, const GUID& a_guid)
		{
			IUnknown* stored = nullptr;
			UINT size = sizeof(stored);
			winrt::com_ptr<PrivateData> found;
			if (SUCCEEDED(a_object->GetPrivateData(a_guid, &size, &stored)) && size == sizeof(stored))
				found.attach(static_cast<PrivateData*>(stored));
			return found;
		}

		PrivateData(const PrivateData&) = delete;
		PrivateData& operator=(const PrivateData&) = delete;

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID a_iid, void** a_out) override
		{
			if (!a_out)
				return E_POINTER;
			*a_out = a_iid == __uuidof(IUnknown) ? static_cast<IUnknown*>(this) : nullptr;
			if (!*a_out)
				return E_NOINTERFACE;
			AddRef();
			return S_OK;
		}
		ULONG STDMETHODCALLTYPE AddRef() override { return references.fetch_add(1, std::memory_order_relaxed) + 1; }
		ULONG STDMETHODCALLTYPE Release() override
		{
			const ULONG left = references.fetch_sub(1, std::memory_order_acq_rel) - 1;
			if (!left)
				delete this;
			return left;
		}

		T value;

	private:
		template <class... Args>
		explicit PrivateData(Args&&... a_args) :
			value{ std::forward<Args>(a_args)... }
		{}
		~PrivateData() = default;

		std::atomic<ULONG> references{ 1 };
	};
}
