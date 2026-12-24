# GoogleTest suite. Runs inside the Docker builder:
#   docker build --build-context srt=./srt --target test .

add_executable(relay_tests
  test_streamid.cpp
  test_mpegts.cpp
  test_ring_buffer.cpp
  test_registry.cpp
  test_config.cpp
  test_api_keys.cpp
  test_verifier.cpp
  test_activation.cpp
  test_stats_json.cpp
  test_observer.cpp
  test_plugin_host.cpp
  test_http.cpp
  test_host_api.cpp
  test_plugin_settings.cpp
  test_plugin_events.cpp
  test_admin_api.cpp
  test_stats_route.cpp
  test_sqlite_storage.cpp
  test_util.cpp
  test_process.cpp
  test_srt_e2e.cpp
  test_srt_trace.cpp
  test_connection_events.cpp
)
target_link_libraries(relay_tests PRIVATE relay_core GTest::gtest_main)
target_compile_options(relay_tests PRIVATE ${RELAY_WARNINGS})

# A trivial signed-plugin fixture: encrypted + signed at test runtime with a
# throwaway key pair (never the real vendor key).
add_library(test_fixture_plugin SHARED fixture_plugin.c)
target_link_libraries(test_fixture_plugin PRIVATE relay_plugin_abi)
target_compile_options(test_fixture_plugin PRIVATE ${RELAY_WARNINGS})
set_target_properties(test_fixture_plugin PROPERTIES PREFIX "")

target_compile_definitions(relay_tests PRIVATE
  TEST_FIXTURE_PLUGIN_PATH="$<TARGET_FILE:test_fixture_plugin>"
  RELAY_SHIPPED_CONFIG="${PROJECT_SOURCE_DIR}/relay.toml"
  RELAY_BINARY_PATH="$<TARGET_FILE:relay>")
add_dependencies(relay_tests test_fixture_plugin relay)

include(GoogleTest)
gtest_discover_tests(relay_tests DISCOVERY_TIMEOUT 60)
