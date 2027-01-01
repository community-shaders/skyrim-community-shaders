# The target of upstream's DirectX-Headers config that the header-only overlay port can offer: Microsoft::DirectX-Headers adds
# the include directory (<directx/d3d12.h>, <dxguids/dxguids.h>).
get_filename_component(
    _directx_headers_prefix
    "${CMAKE_CURRENT_LIST_DIR}/../.."
    ABSOLUTE
)
if(NOT TARGET Microsoft::DirectX-Headers)
    add_library(Microsoft::DirectX-Headers INTERFACE IMPORTED)
    set_target_properties(
        Microsoft::DirectX-Headers
        PROPERTIES
            INTERFACE_INCLUDE_DIRECTORIES "${_directx_headers_prefix}/include"
    )
endif()
set(directx-headers_FOUND TRUE)
set(DirectX-Headers_FOUND TRUE)
unset(_directx_headers_prefix)
