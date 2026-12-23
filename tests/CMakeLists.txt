# Model Cache test suite.
function(model_cache_test_program name)
  add_executable(${name} test_main.cpp ${ARGN})
  target_link_libraries(${name} PRIVATE ModelCache::model_cache)
  target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_compile_features(${name} PRIVATE cxx_std_20)
endfunction()

model_cache_test_program(model_cache_tests
  test_basic.cpp
  test_compatibility.cpp
  test_manifest.cpp
  test_dependency.cpp
  test_dedup_refcount.cpp
  test_alias_generation.cpp
  test_validation_quarantine.cpp
  test_pinning.cpp
  test_eviction_admission.cpp
  test_snapshot_stats.cpp
  test_serialization_adversarial.cpp
  test_concurrency.cpp
  test_property.cpp
  test_api.cpp
)
# The long cases have entries of their own, so that ctest can run them side by side.
set(long_cases property_randomized_ops concurrent_ingest_lookup concurrent_mixed_ops
  reuse_plan_is_safe_against_concurrent_removal)
add_test(NAME model_cache_tests COMMAND model_cache_tests --except ${long_cases})
foreach(case IN LISTS long_cases)
  add_test(NAME ${case} COMMAND model_cache_tests ${case})
endforeach()

model_cache_test_program(model_cache_regression_tests test_regressions.cpp)
add_test(NAME model_cache_regression_tests COMMAND model_cache_regression_tests)

if(WIN32 AND MODEL_CACHE_BUILD_CLI)
  model_cache_test_program(model_cache_cli_tests test_cli.cpp)
  target_compile_definitions(model_cache_cli_tests PRIVATE MODEL_CACHE_CLI="$<TARGET_FILE:model-cache>")
  add_dependencies(model_cache_cli_tests model-cache)
  if(MSVC)
    add_test(NAME model_cache_cli_tests COMMAND model_cache_cli_tests)
  else()
    # Without the manifest the program takes its arguments in the system code page.
    add_test(NAME model_cache_cli_tests COMMAND model_cache_cli_tests --except cli_names_in_any_language)
  endif()
endif()
