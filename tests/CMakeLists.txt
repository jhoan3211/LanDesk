include(FetchContent)

# GoogleTest fijado a una versi?n exacta. gtest_force_shared_crt alinea el runtime con el resto del proyecto.
set(gtest_force_shared_crt OFF CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_Declare(googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.18.0.zip
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(googletest)

include(GoogleTest)

add_executable(lancast-core-tests
    core/bitrate_test.cpp
    core/types_test.cpp
    core/json_writer_test.cpp
    core/fec_test.cpp
    core/media_test.cpp
    core/protocol_test.cpp
    core/settings_test.cpp
    core/audio_resample_test.cpp
    core/json_reader_test.cpp
    core/fuzz_test.cpp
    core/adapt_test.cpp
    core/subframe_test.cpp)
target_link_libraries(lancast-core-tests PRIVATE lancast::core GTest::gtest_main)
lancast_set_warnings(lancast-core-tests)
gtest_discover_tests(lancast-core-tests)

# Pruebas contra el hardware real de la m?quina (requieren al menos una GPU y un monitor).
add_executable(lancast-platform-tests
    platform/enumeration_test.cpp
    platform/pipeline_test.cpp
    platform/system_test.cpp
    platform/color_test.cpp
    platform/present_test.cpp
    platform/encode_bench.cpp
    platform/gamepad_test.cpp
    platform/calibration_test.cpp
    platform/audio_test.cpp
    platform/upscale_bench.cpp
    ${PROJECT_SOURCE_DIR}/cmake/lancast.manifest)
target_link_libraries(lancast-platform-tests PRIVATE lancast::platform GTest::gtest_main d3d11 dxgi winmm)
lancast_set_warnings(lancast-platform-tests)
gtest_discover_tests(lancast-platform-tests PROPERTIES LABELS hardware)

# Extremo a extremo: host + cliente reales sobre loopback.
add_executable(lancast-e2e-tests
    e2e/session_test.cpp
    ${PROJECT_SOURCE_DIR}/cmake/lancast.manifest)
target_link_libraries(lancast-e2e-tests PRIVATE lancast::host lancast::client GTest::gtest_main d3d11 dxgi)
lancast_set_warnings(lancast-e2e-tests)
gtest_discover_tests(lancast-e2e-tests PROPERTIES LABELS hardware DISCOVERY_TIMEOUT 30)

# Cliente real (el del PC) para las pruebas del host del tel?fono (android/core, Kotlin/JVM).
add_executable(lancast-test-client
    interop/test_client.cpp
    ${PROJECT_SOURCE_DIR}/cmake/lancast.manifest)
target_link_libraries(lancast-test-client PRIVATE lancast::client)
lancast_set_warnings(lancast-test-client)

# Host real para las pruebas de interoperabilidad del cliente Android (android/core, Kotlin/JVM).
add_executable(lancast-test-host
    interop/test_host.cpp
    ${PROJECT_SOURCE_DIR}/cmake/lancast.manifest)
target_link_libraries(lancast-test-host PRIVATE lancast::host d3d11 dxgi)
lancast_set_warnings(lancast-test-host)

# Sonda de red contra un host real (otro PC): compara ritmos de envío midiendo pérdida, FEC y tiempo de red.
add_executable(lancast-net-probe
    interop/net_probe.cpp
    ${PROJECT_SOURCE_DIR}/cmake/lancast.manifest)
target_link_libraries(lancast-net-probe PRIVATE lancast::client)
lancast_set_warnings(lancast-net-probe)
