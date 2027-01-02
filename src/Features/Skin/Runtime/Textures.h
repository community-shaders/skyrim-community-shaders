#pragma once

namespace SkinTextures
{
	struct Resource
	{
		winrt::com_ptr<ID3D11ShaderResourceView> view;
		uint64_t fingerprint = 0;
		bool reconstructNormal = false;
		std::string error;
	};
	/// File job (SkinFiles::Lane): reads and decodes the DDS and makes its view. Never throws; error says why there is no view.
	Resource Load(const std::string& a_path);
	/// Decodes and validates a DDS once, returning its source format (UNKNOWN for an empty path).
	DXGI_FORMAT Validate(const std::string& a_path);
}
