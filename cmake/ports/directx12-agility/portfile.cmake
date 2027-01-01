# vcpkg's own port is older and brings the debug layer and tools. Only the runtime ships: the package's licence lists
# D3D12Core.dll as distributable. The headers come from directx-headers.
set(VCPKG_BUILD_TYPE release)
set(VCPKG_POLICY_DLLS_IN_STATIC_LIBRARY enabled)
set(VCPKG_POLICY_DLLS_WITHOUT_LIBS enabled)

vcpkg_download_distfile(
    ARCHIVE
    URLS "https://api.nuget.org/v3-flatcontainer/microsoft.direct3d.d3d12/${VERSION}/microsoft.direct3d.d3d12.${VERSION}.nupkg"
    FILENAME "microsoft.direct3d.d3d12.${VERSION}.zip"
    SHA512 fa29032d4b20c86c43f777b58fbfc6bd3cb317836cc9b617c9decc4a8e1213554fb4fd802a3aee7609369a72ea1712630cf21015c835c6cdc56c4457a9837eb6
)
vcpkg_extract_source_archive(
    PACKAGE_PATH
    ARCHIVE "${ARCHIVE}"
    NO_REMOVE_ONE_LEVEL
)

file(
    INSTALL "${PACKAGE_PATH}/build/native/bin/x64/D3D12Core.dll"
    DESTINATION "${CURRENT_PACKAGES_DIR}/bin"
)
# The D3D12SDKVersion of 1.621.0 is 621.
string(REGEX REPLACE "^1\\.([0-9]+)\\..*$" "\\1" _sdk_version "${VERSION}")
file(
    WRITE "${CURRENT_PACKAGES_DIR}/include/directx12-agility/version.h"
    "#pragma once\n#define D3D12_AGILITY_SDK_VERSION ${_sdk_version}\n"
)
vcpkg_install_copyright(FILE_LIST "${PACKAGE_PATH}/LICENSE.txt")
