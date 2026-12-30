#pragma once

namespace SkinEditor
{
	/// One picker session. Background reads operate only on visible DDS files.
	class OverlayThumbnails
	{
	public:
		struct Image
		{
			winrt::com_ptr<ID3D11ShaderResourceView> view;
			size_t width = 0, height = 0;
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
			bool failed = false;
		};
		/// A pending image has no view yet.
		const Image& Get(const std::string& a_path);
		void Clear();

	private:
		struct State;
		std::shared_ptr<State> state;
	};
}
