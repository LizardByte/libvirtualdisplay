include(GoogleTest)

if(NOT TARGET lizardbyte::test_support)
    message(FATAL_ERROR "libvirtualdisplay tests require lizardbyte::test_support")
endif()

file(GLOB_RECURSE TEST_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/unit/*.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/unit/*.h")

add_executable(test_libvirtualdisplay ${TEST_SOURCES})
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_include_directories(test_libvirtualdisplay PRIVATE
            "${_LIBVIRTUALDISPLAY_LINUX_ROOT}/virtualdisplay-drm")
endif()
target_link_libraries(test_libvirtualdisplay
        PRIVATE
        gmock_main
        lizardbyte::test_support
        libvirtualdisplay::driver)
if(TARGET gen_driver_inf)
    add_dependencies(test_libvirtualdisplay gen_driver_inf)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND BUILD_VIRTUALDISPLAY_KWIN_BACKEND)
    # The tests run a compositor stand-in on a private socket.
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(LIBVIRTUALDISPLAY_TEST_WAYLAND REQUIRED IMPORTED_TARGET wayland-server)
    if(NOT PLASMA_WAYLAND_PROTOCOLS_DIR)
        find_package(PlasmaWaylandProtocols 1.23 REQUIRED CONFIG)
    endif()
    foreach(_protocol IN ITEMS kde-output-device-v2 kde-output-management-v2 zkde-screencast-unstable-v1)
        set(_xml "${PLASMA_WAYLAND_PROTOCOLS_DIR}/${_protocol}.xml")
        set(_header "${CMAKE_CURRENT_BINARY_DIR}/${_protocol}-server-protocol.h")
        add_custom_command(OUTPUT "${_header}"
                COMMAND "${LIBVIRTUALDISPLAY_WAYLAND_SCANNER}" server-header "${_xml}" "${_header}"
                DEPENDS "${_xml}"
                VERBATIM)
        target_sources(test_libvirtualdisplay PRIVATE "${_header}")
    endforeach()
    target_include_directories(test_libvirtualdisplay PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(test_libvirtualdisplay PRIVATE PkgConfig::LIBVIRTUALDISPLAY_TEST_WAYLAND)
endif()

gtest_discover_tests(test_libvirtualdisplay)

# The driver INF is a generated artifact: its security-critical values come from the
# device_identity source of truth via gen_driver_inf. Verify the committed INF stays in
# sync instead of scraping its text from a unit test.
add_test(NAME driver_inf_in_sync
        COMMAND gen_driver_inf --check
            "${PROJECT_SOURCE_DIR}/src/driver/windows_driver/LizardByteVirtualDisplay.inf.in"
            "${PROJECT_SOURCE_DIR}/src/driver/windows_driver/LizardByteVirtualDisplay.inf")

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(test_kwin_native_abi "${PROJECT_SOURCE_DIR}/tests/linux/test-kwin-native-abi.cpp")
    target_link_libraries(test_kwin_native_abi PRIVATE ${CMAKE_DL_LIBS})
    add_library(kwin_abi_fixture_a SHARED "${PROJECT_SOURCE_DIR}/tests/linux/kwin-abi-fixture.cpp")
    add_library(kwin_abi_fixture_b SHARED "${PROJECT_SOURCE_DIR}/tests/linux/kwin-abi-fixture.cpp")
    target_compile_definitions(kwin_abi_fixture_a PRIVATE KWIN_ABI_FIXTURE_VALUE=680)
    target_compile_definitions(kwin_abi_fixture_b PRIVATE KWIN_ABI_FIXTURE_VALUE=681)
    set_target_properties(kwin_abi_fixture_a PROPERTIES PREFIX "" SUFFIX "" OUTPUT_NAME "libkwin.so.6.8.0")
    set_target_properties(kwin_abi_fixture_b PROPERTIES PREFIX "" SUFFIX "" OUTPUT_NAME "libkwin.so.6.8.1")
    add_dependencies(test_kwin_native_abi kwin_abi_fixture_a kwin_abi_fixture_b)
    # Linux CI builds this aggregate target before running all CTest entries.
    add_dependencies(test_libvirtualdisplay test_kwin_native_abi)
    add_test(NAME linux_kwin_native_abi COMMAND test_kwin_native_abi
            "$<TARGET_FILE:kwin_abi_fixture_a>" "$<TARGET_FILE:kwin_abi_fixture_b>")
    if(TARGET virtualdisplay_kwin_gpu)
        find_package(PkgConfig REQUIRED)
        pkg_check_modules(LIBVIRTUALDISPLAY_TEST_KWIN REQUIRED IMPORTED_TARGET libdrm gbm)
        add_executable(test_kwin_gpu_routing "${PROJECT_SOURCE_DIR}/tests/linux/test-kwin-gpu-routing.cpp")
        target_link_libraries(test_kwin_gpu_routing PRIVATE
                PkgConfig::LIBVIRTUALDISPLAY_TEST_KWIN lizardbyte::common ${CMAKE_DL_LIBS})
        add_test(NAME linux_kwin_gpu_routing COMMAND test_kwin_gpu_routing)
        get_target_property(_kwin_bridge_definitions virtualdisplay_kwin_gpu COMPILE_DEFINITIONS)
        if("${_kwin_bridge_definitions}" MATCHES "VIRTUALDISPLAY_KWIN_NATIVE_ALLOCATOR=1")
            find_package(Qt6 COMPONENTS Core REQUIRED)
            find_package(Threads REQUIRED)
            add_executable(test_kwin_gpu_routing_native "${PROJECT_SOURCE_DIR}/tests/linux/test-kwin-gpu-routing.cpp")
            target_include_directories(test_kwin_gpu_routing_native PRIVATE "${LIBVIRTUALDISPLAY_KWIN_INCLUDE_DIR}")
            target_compile_definitions(test_kwin_gpu_routing_native PRIVATE
                    ${_kwin_bridge_definitions})
            target_link_libraries(test_kwin_gpu_routing_native PRIVATE
                    PkgConfig::LIBVIRTUALDISPLAY_TEST_KWIN
                    lizardbyte::common
                    Qt6::Core "${LIBVIRTUALDISPLAY_KWIN_LIBRARY}" Threads::Threads ${CMAKE_DL_LIBS})
            add_test(NAME linux_kwin_gpu_routing_native COMMAND test_kwin_gpu_routing_native)
            pkg_check_modules(LIBVIRTUALDISPLAY_TEST_EGL REQUIRED IMPORTED_TARGET egl epoxy)
            add_executable(test_kwin_native_allocation
                    "${PROJECT_SOURCE_DIR}/tests/linux/test-kwin-native-allocation.cpp")
            set_target_properties(test_kwin_native_allocation PROPERTIES ENABLE_EXPORTS ON)
            target_include_directories(test_kwin_native_allocation PRIVATE "${LIBVIRTUALDISPLAY_KWIN_INCLUDE_DIR}")
            target_compile_definitions(test_kwin_native_allocation PRIVATE ${_kwin_bridge_definitions})
            target_link_libraries(test_kwin_native_allocation PRIVATE
                    PkgConfig::LIBVIRTUALDISPLAY_TEST_KWIN PkgConfig::LIBVIRTUALDISPLAY_TEST_EGL
                    lizardbyte::common
                    Qt6::Core "${LIBVIRTUALDISPLAY_KWIN_LIBRARY}" ${CMAKE_DL_LIBS})
            add_test(NAME linux_kwin_native_allocation COMMAND test_kwin_native_allocation)
            set_tests_properties(linux_kwin_native_allocation PROPERTIES SKIP_RETURN_CODE 77 LABELS "integration;gpu")
        endif()
    endif()
    find_program(LIBVIRTUALDISPLAY_BASH_EXECUTABLE bash)
    if(LIBVIRTUALDISPLAY_BASH_EXECUTABLE)
        add_test(NAME linux_vkms_setup
                COMMAND "${LIBVIRTUALDISPLAY_BASH_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/tests/linux/test-virtualdisplay-vkms.sh"
                    "${_LIBVIRTUALDISPLAY_LINUX_ROOT}/packaging/virtualdisplay-vkms")
        add_test(NAME linux_drm_install
                COMMAND "${LIBVIRTUALDISPLAY_BASH_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/tests/linux/test-virtualdisplay-drm-install.sh"
                    "${_LIBVIRTUALDISPLAY_LINUX_ROOT}/packaging/virtualdisplay-drm-install.in")
        add_test(NAME linux_drm_build_module
                COMMAND "${LIBVIRTUALDISPLAY_BASH_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/tests/linux/test-virtualdisplay-drm-build-module.sh"
                    "${_LIBVIRTUALDISPLAY_LINUX_ROOT}/virtualdisplay-drm/build-module"
                    "${_LIBVIRTUALDISPLAY_LINUX_ROOT}/virtualdisplay-drm/dkms.conf.in")
    endif()

    find_program(LIBVIRTUALDISPLAY_PYTHON_EXECUTABLE NAMES python3)
    if(LIBVIRTUALDISPLAY_PYTHON_EXECUTABLE)
        # The CTest command invokes this helper by its target-file path. Ensure
        # it is included when CI builds only test_libvirtualdisplay.
        if(TARGET virtualdisplay_vkms_peercred)
            add_dependencies(test_libvirtualdisplay virtualdisplay_vkms_peercred)
        endif()

        add_test(NAME linux_drm_native_allocation
                COMMAND "${LIBVIRTUALDISPLAY_PYTHON_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/tests/linux/test-native-dumb-allocation.py"
                    "${_LIBVIRTUALDISPLAY_LINUX_ROOT}/virtualdisplay-drm")
        add_test(NAME linux_vkms_peercred
                COMMAND "${LIBVIRTUALDISPLAY_PYTHON_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/tests/linux/test-vkms-peercred.py"
                    "$<TARGET_FILE:virtualdisplay_vkms_peercred>")
        add_test(NAME linux_drm_contract
                COMMAND "${LIBVIRTUALDISPLAY_PYTHON_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/tests/linux/test-virtualdisplay-drm-contract.py"
                    "${_LIBVIRTUALDISPLAY_LINUX_ROOT}/virtualdisplay-drm")
        add_test(NAME linux_kwin_gpu_bridge_contract
                COMMAND "${LIBVIRTUALDISPLAY_PYTHON_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/tests/linux/test-kwin-gpu-bridge-contract.py"
                    "${_LIBVIRTUALDISPLAY_LINUX_ROOT}")
    endif()
endif()
