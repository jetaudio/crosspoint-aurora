# The library builder's in-memory HalStorage already enumerates directories,
# which is all the registry scan needs. Its directory is listed last so the
# real Memory.h (the registry needs shrinkToFit) wins over the stub there.
function(add_vector_font_registry_test name)
  add_executable(${name} ${ARGN} ${REPO_ROOT}/lib/EpdFont/SdCardFontRegistry.cpp)
  target_compile_definitions(${name} PRIVATE BOARD_HAS_PSRAM)
  target_include_directories(${name} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${REPO_ROOT}/lib/EpdFont
    ${REPO_ROOT}/lib/Memory
    ${REPO_ROOT}/test/library_builder/stubs
  )
  target_link_libraries(${name} PRIVATE crosspoint_test_common GTest::gtest_main)
  gtest_discover_tests(${name})
endfunction()

add_vector_font_registry_test(VectorFontRegistryTest
  VectorFontRegistryFileNames.cpp
  VectorFontRegistryStyleSelection.cpp
)

add_vector_font_registry_test(EmbeddedFontRegistryTest EmbeddedFontRegistry.cpp)
target_compile_definitions(EmbeddedFontRegistryTest PRIVATE CROSSPOINT_EMBEDDED_FONT_FAMILY="Embedded")
