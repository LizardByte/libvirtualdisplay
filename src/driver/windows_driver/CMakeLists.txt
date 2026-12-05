if(NOT WIN32 OR NOT MSVC)
    message(FATAL_ERROR "BUILD_VIRTUALDISPLAY_WINDOWS_DRIVER requires a Windows MSVC/WDK build environment")
endif()

set(VDD_DRIVER_TARGET LizardByteVirtualDisplay)
set(VDD_DRIVER_WDF_VERSION "2.25" CACHE STRING "UMDF version for the Windows virtual display driver" FORCE)
set(VDD_DRIVER_IDDCX_VERSION "1.10" CACHE STRING
        "IddCx include/library version for the Windows virtual display driver" FORCE)
set(VDD_DRIVER_PLATFORM "${CMAKE_VS_PLATFORM_NAME}")
if(VDD_DRIVER_INF_GENERATED)
    set(VDD_DRIVER_INF "${VDD_DRIVER_INF_GENERATED}")
else()
    set(VDD_DRIVER_INF "${CMAKE_CURRENT_SOURCE_DIR}/LizardByteVirtualDisplay.inf")
endif()

if(NOT VDD_DRIVER_PLATFORM)
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        set(VDD_DRIVER_PLATFORM "x64")
    else()
        set(VDD_DRIVER_PLATFORM "x86")
    endif()
endif()

if(VDD_DRIVER_PLATFORM MATCHES "^[Xx]64$|^[Aa][Mm][Dd]64$")
    set(VDD_DRIVER_WDK_ARCH "x64")
    set(VDD_DRIVER_INF2CAT_OS "10_X64")
else()
    message(FATAL_ERROR "Windows virtual display driver packaging currently supports only x64/amd64; "
            "got ${VDD_DRIVER_PLATFORM}")
endif()

set(_vdd_driver_default_wdk_root "C:/Program Files (x86)/Windows Kits/10")

# Set result when the SDK under root contains the requested WDF and IddCx files for version.
function(_vdd_driver_sdk_is_usable result root version)
    set(usable FALSE)
    if(root AND version)
        string(REGEX REPLACE "\\\\$" "" sdk_root "${root}")
        string(REGEX REPLACE "\\\\$" "" sdk_version "${version}")
        set(wdf_lib "${sdk_root}/Lib/wdf/umdf/${VDD_DRIVER_WDK_ARCH}/${VDD_DRIVER_WDF_VERSION}")
        set(iddcx_lib "${sdk_root}/Lib/${sdk_version}/um/${VDD_DRIVER_WDK_ARCH}/iddcx")
        if(EXISTS "${sdk_root}/Include/wdf/umdf/${VDD_DRIVER_WDF_VERSION}" AND
                EXISTS "${wdf_lib}/WdfDriverStubUm.lib" AND
                EXISTS "${iddcx_lib}/${VDD_DRIVER_IDDCX_VERSION}/IddCxStub.lib")
            set(usable TRUE)
        endif()
    endif()
    set(${result} "${usable}" PARENT_SCOPE)
endfunction()

# Set result to the newest usable SDK version under root, or an empty string.
function(_vdd_driver_find_sdk_version result root)
    set(resolved_version "")
    if(root AND EXISTS "${root}/Lib")
        file(GLOB sdk_dirs LIST_DIRECTORIES true "${root}/Lib/[0-9]*")
        set(sdk_versions)
        foreach(sdk_dir IN LISTS sdk_dirs)
            get_filename_component(sdk_version "${sdk_dir}" NAME)
            if(sdk_version MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+\\.[0-9]+$")
                list(APPEND sdk_versions "${sdk_version}")
            endif()
        endforeach()
        list(SORT sdk_versions COMPARE NATURAL ORDER DESCENDING)
        foreach(sdk_version IN LISTS sdk_versions)
            _vdd_driver_sdk_is_usable(usable "${root}" "${sdk_version}")
            if(usable)
                set(resolved_version "${sdk_version}")
                break()
            endif()
        endforeach()
    endif()
    set(${result} "${resolved_version}" PARENT_SCOPE)
endfunction()

set(_vdd_driver_candidate_roots)
if(VDD_DRIVER_WDK_ROOT)
    list(APPEND _vdd_driver_candidate_roots "${VDD_DRIVER_WDK_ROOT}")
endif()
if("$ENV{WindowsSdkDir}")
    list(APPEND _vdd_driver_candidate_roots "$ENV{WindowsSdkDir}")
endif()
list(APPEND _vdd_driver_candidate_roots "${_vdd_driver_default_wdk_root}")
list(REMOVE_DUPLICATES _vdd_driver_candidate_roots)

set(_vdd_driver_preferred_sdk_version "${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}")
if(NOT _vdd_driver_preferred_sdk_version)
    set(_vdd_driver_preferred_sdk_version "$ENV{WindowsSDKVersion}")
endif()
string(REGEX REPLACE "\\\\$" "" _vdd_driver_preferred_sdk_version "${_vdd_driver_preferred_sdk_version}")

set(VDD_DRIVER_SDK_VERSION "")
foreach(vdd_driver_candidate_root IN LISTS _vdd_driver_candidate_roots)
    cmake_path(ABSOLUTE_PATH vdd_driver_candidate_root NORMALIZE OUTPUT_VARIABLE vdd_driver_candidate_root)
    if(_vdd_driver_preferred_sdk_version)
        _vdd_driver_sdk_is_usable(_vdd_driver_preferred_usable
                "${vdd_driver_candidate_root}" "${_vdd_driver_preferred_sdk_version}")
        if(_vdd_driver_preferred_usable)
            set(VDD_DRIVER_WDK_ROOT "${vdd_driver_candidate_root}" CACHE PATH
                    "Windows Kits root used for the Windows virtual display driver" FORCE)
            set(VDD_DRIVER_SDK_VERSION "${_vdd_driver_preferred_sdk_version}")
            break()
        endif()
    endif()

    _vdd_driver_find_sdk_version(_vdd_driver_resolved_sdk_version "${vdd_driver_candidate_root}")
    if(_vdd_driver_resolved_sdk_version)
        set(VDD_DRIVER_WDK_ROOT "${vdd_driver_candidate_root}" CACHE PATH
                "Windows Kits root used for the Windows virtual display driver" FORCE)
        set(VDD_DRIVER_SDK_VERSION "${_vdd_driver_resolved_sdk_version}")
        break()
    endif()
endforeach()

if(NOT VDD_DRIVER_SDK_VERSION)
    message(FATAL_ERROR "Unable to find a WDK/SDK version with required WDF and IddCx files "
            "for ${VDD_DRIVER_TARGET}")
endif()

if(NOT VDD_DRIVER_WDK_ROOT)
    message(FATAL_ERROR "VDD_DRIVER_WDK_ROOT is required to build ${VDD_DRIVER_TARGET}")
endif()

cmake_path(ABSOLUTE_PATH VDD_DRIVER_WDK_ROOT NORMALIZE OUTPUT_VARIABLE VDD_DRIVER_WDK_ROOT)
set(_vdd_driver_sdk_lib "${VDD_DRIVER_WDK_ROOT}/Lib/${VDD_DRIVER_SDK_VERSION}")
set(_vdd_driver_arch_lib "${_vdd_driver_sdk_lib}/um/${VDD_DRIVER_WDK_ARCH}")
set(_vdd_driver_wdf_lib "${VDD_DRIVER_WDK_ROOT}/Lib/wdf/umdf/${VDD_DRIVER_WDK_ARCH}")
set(_vdd_driver_iddcx_lib "${_vdd_driver_arch_lib}/iddcx/${VDD_DRIVER_IDDCX_VERSION}/IddCxStub.lib")
if(NOT EXISTS "${_vdd_driver_iddcx_lib}")
    message(FATAL_ERROR "Unable to find IddCxStub.lib under VDD_DRIVER_WDK_ROOT=${VDD_DRIVER_WDK_ROOT}")
endif()
unset(_vdd_driver_default_wdk_root)
unset(_vdd_driver_candidate_roots)
unset(_vdd_driver_preferred_sdk_version)
unset(_vdd_driver_preferred_usable)
unset(_vdd_driver_resolved_sdk_version)
unset(vdd_driver_candidate_root)

add_library(${VDD_DRIVER_TARGET} SHARED
        driver_main.cpp
        "${VDD_DRIVER_INF}")
if(TARGET gen_driver_package_inf)
    add_dependencies(${VDD_DRIVER_TARGET} gen_driver_package_inf)
endif()

find_program(VDD_DRIVER_TRACEWPP
        NAMES TraceWPP.exe tracewpp.exe
        PATHS
        "${VDD_DRIVER_WDK_ROOT}/bin/${VDD_DRIVER_SDK_VERSION}/x64"
        "${VDD_DRIVER_WDK_ROOT}/bin/${VDD_DRIVER_SDK_VERSION}/x86"
        NO_DEFAULT_PATH)

if(NOT VDD_DRIVER_TRACEWPP)
    message(FATAL_ERROR "TraceWPP.exe is required to build ${VDD_DRIVER_TARGET} WPP/IFR tracing")
endif()

set(VDD_DRIVER_WPP_TMH "${CMAKE_CURRENT_BINARY_DIR}/driver_main.tmh")
set(VDD_DRIVER_WPP_CONFIG "${VDD_DRIVER_WDK_ROOT}/bin/${VDD_DRIVER_SDK_VERSION}/WppConfig/Rev1")
add_custom_command(OUTPUT "${VDD_DRIVER_WPP_TMH}"
        COMMAND "${VDD_DRIVER_TRACEWPP}"
        -um
        -dll
        -DWPP_MACRO_USE_KM_VERSION_FOR_UM=1
        -DENABLE_WPP_RECORDER=1
        "-I${VDD_DRIVER_WPP_CONFIG}"
        "-func:TraceEvents(LEVEL,FLAGS,MSG,...)"
        "-oDir:${CMAKE_CURRENT_BINARY_DIR}"
        driver_main.cpp
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/driver_main.cpp"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Generating WPP trace definitions for the Windows driver"
        VERBATIM)
add_custom_target(${VDD_DRIVER_TARGET}WppTrace
        DEPENDS "${VDD_DRIVER_WPP_TMH}"
        COMMENT "Prepare the driver trace header")
add_dependencies(${VDD_DRIVER_TARGET} ${VDD_DRIVER_TARGET}WppTrace)

target_link_libraries(${VDD_DRIVER_TARGET}
        PRIVATE
        libvirtualdisplay::driver
        advapi32
        avrt
        d3d11
        dxgi
        wtsapi32
        "${_vdd_driver_iddcx_lib}"
        "${_vdd_driver_wdf_lib}/${VDD_DRIVER_WDF_VERSION}/WdfDriverStubUm.lib"
        "${_vdd_driver_arch_lib}/wpprecorderum.lib"
        "${_vdd_driver_arch_lib}/ntdll.lib")
unset(_vdd_driver_arch_lib)
unset(_vdd_driver_iddcx_lib)
unset(_vdd_driver_sdk_lib)
unset(_vdd_driver_wdf_lib)

target_include_directories(${VDD_DRIVER_TARGET}
        PRIVATE
        "${CMAKE_CURRENT_BINARY_DIR}"
        "${VDD_DRIVER_WDK_ROOT}/Include/wdf/umdf/${VDD_DRIVER_WDF_VERSION}"
        "${VDD_DRIVER_WDK_ROOT}/Include/${VDD_DRIVER_SDK_VERSION}/um"
        "${VDD_DRIVER_WDK_ROOT}/Include/${VDD_DRIVER_SDK_VERSION}/shared"
        "${VDD_DRIVER_WDK_ROOT}/Include/${VDD_DRIVER_SDK_VERSION}/ucrt"
        "${VDD_DRIVER_WDK_ROOT}/Include/${VDD_DRIVER_SDK_VERSION}/um/iddcx/${VDD_DRIVER_IDDCX_VERSION}")

target_compile_definitions(${VDD_DRIVER_TARGET}
        PRIVATE
        UNICODE
        _UNICODE
        NOMINMAX
        UMDF_DRIVER
        UMDF_VERSION_MAJOR=2
        UMDF_VERSION_MINOR=25
        UMDF_MINIMUM_VERSION_REQUIRED=25
        _ATL_NO_WIN_SUPPORT
        IDDCX_VERSION_MAJOR=1
        IDDCX_VERSION_MINOR=10
        IDDCX_MINIMUM_VERSION_REQUIRED=4
        WPP_MACRO_USE_KM_VERSION_FOR_UM=1
        ENABLE_WPP_RECORDER=1)

set_target_properties(${VDD_DRIVER_TARGET}
        PROPERTIES
        PREFIX ""
        OUTPUT_NAME "LizardByteVirtualDisplay"
        SUFFIX ".dll")

# Keep the package inputs as real build outputs. A POST_BUILD-only copy does not
# run when only the INF changes, which can leave pnputil installing a stale driver package.
set(VDD_DRIVER_PACKAGE_DIR "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/driver-package")
set(VDD_DRIVER_PACKAGED_INF "${VDD_DRIVER_PACKAGE_DIR}/LizardByteVirtualDisplay.inf")
set(VDD_DRIVER_PACKAGED_DLL "${VDD_DRIVER_PACKAGE_DIR}/LizardByteVirtualDisplay.dll")
add_custom_command(OUTPUT "${VDD_DRIVER_PACKAGED_INF}" "${VDD_DRIVER_PACKAGED_DLL}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${VDD_DRIVER_PACKAGE_DIR}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${VDD_DRIVER_INF}"
                "${VDD_DRIVER_PACKAGED_INF}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:${VDD_DRIVER_TARGET}>"
                "${VDD_DRIVER_PACKAGED_DLL}"
        DEPENDS ${VDD_DRIVER_TARGET} "${VDD_DRIVER_INF}"
        COMMENT "Copying the INF and DLL into the driver package"
        VERBATIM)

find_program(VDD_DRIVER_INF2CAT
        NAMES Inf2Cat.exe
        PATHS
        "${VDD_DRIVER_WDK_ROOT}/bin/${VDD_DRIVER_SDK_VERSION}/x86"
        "${VDD_DRIVER_WDK_ROOT}/bin/${VDD_DRIVER_SDK_VERSION}/x64"
        NO_DEFAULT_PATH)

if(NOT VDD_DRIVER_INF2CAT)
    message(FATAL_ERROR "Inf2Cat.exe is required to package ${VDD_DRIVER_TARGET}")
endif()

set(VDD_DRIVER_PACKAGED_CAT "${VDD_DRIVER_PACKAGE_DIR}/lizardbytevirtualdisplay.cat")
add_custom_command(OUTPUT "${VDD_DRIVER_PACKAGED_CAT}"
        COMMAND "${VDD_DRIVER_INF2CAT}" "/driver:${VDD_DRIVER_PACKAGE_DIR}" /os:${VDD_DRIVER_INF2CAT_OS}
        DEPENDS "${VDD_DRIVER_PACKAGED_INF}" "${VDD_DRIVER_PACKAGED_DLL}"
        COMMENT "Generating the Windows driver catalog"
        VERBATIM)
add_custom_target(${VDD_DRIVER_TARGET}PackageFiles ALL
        DEPENDS "${VDD_DRIVER_PACKAGED_CAT}"
        COMMENT "Build the Windows driver package files")

install(TARGETS ${VDD_DRIVER_TARGET} RUNTIME DESTINATION driver)
install(FILES "$<TARGET_PDB_FILE:${VDD_DRIVER_TARGET}>" DESTINATION driver
        CONFIGURATIONS Debug RelWithDebInfo OPTIONAL)
install(FILES "${VDD_DRIVER_PACKAGED_INF}" DESTINATION driver)
install(FILES "${VDD_DRIVER_PACKAGED_CAT}" DESTINATION driver RENAME LizardByteVirtualDisplay.cat)
install(FILES "${VDD_DRIVER_PACKAGE_DIR}/LizardByteVirtualDisplay.cer" DESTINATION driver OPTIONAL)
