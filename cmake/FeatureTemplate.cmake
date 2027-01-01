# Compiles docs/new-feature-template as the plugin's sources are compiled, so that a change to an interface it uses fails the build
# instead of the first person who copies it. The objects are in no DLL. CI turns it on.
option(CS_BUILD_TEMPLATE "Compile docs/new-feature-template" OFF)
if(CS_BUILD_TEMPLATE)
    set(_cs_template ${CMAKE_SOURCE_DIR}/docs/new-feature-template)
    add_library(
        NewFeatureTemplate
        OBJECT
        ${_cs_template}/NewFeature.cpp
        ${_cs_template}/NewFeature/NewFeaturePasses.cpp
    )
    target_compile_features(NewFeatureTemplate PRIVATE cxx_std_23)
    target_include_directories(
        NewFeatureTemplate
        PRIVATE
            ${CMAKE_SOURCE_DIR}/tests/NewFeatureTemplate
            "${_cs_template}/New Feature/Shaders"
            $<TARGET_PROPERTY:${PROJECT_NAME},INCLUDE_DIRECTORIES>
    )
    target_compile_definitions(
        NewFeatureTemplate
        PRIVATE $<TARGET_PROPERTY:${PROJECT_NAME},COMPILE_DEFINITIONS>
    )
    target_compile_options(
        NewFeatureTemplate
        PRIVATE $<TARGET_PROPERTY:${PROJECT_NAME},COMPILE_OPTIONS>
    )
    # The packages' include folders count as system folders only for a target that links them.
    target_link_libraries(
        NewFeatureTemplate
        PRIVATE
            $<COMPILE_ONLY:$<TARGET_PROPERTY:${PROJECT_NAME},LINK_LIBRARIES>>
    )
    # Its own precompiled header: Clang refuses one built with other defines, and a DLL's sources have <name>_EXPORTS.
    target_precompile_headers(
        NewFeatureTemplate
        PRIVATE
            ${CMAKE_SOURCE_DIR}/include/PCH.h
            ${CMAKE_SOURCE_DIR}/include/PCHRenderGraph.h
            ${CMAKE_SOURCE_DIR}/tests/NewFeatureTemplate/Registration.h
    )
    set_target_properties(
        NewFeatureTemplate
        PROPERTIES CXX_SCAN_FOR_MODULES OFF
    )
    add_dependencies(${PROJECT_NAME} NewFeatureTemplate)
endif()
