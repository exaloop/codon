find_package(Python3 3.8 COMPONENTS Interpreter REQUIRED)

set(CODON_HOST_CONSTANTS_SCRIPT
  "${CMAKE_SOURCE_DIR}/scripts/generate_host_constants.py"
)
set(CODON_HOST_CONSTANTS_C "${CMAKE_BINARY_DIR}/host_constants_gen.c")
set(CODON_HOST_CONSTANTS_FILE
  "${CMAKE_BINARY_DIR}/stdlib/internal/generated/const.codon"
)

add_custom_command(
  OUTPUT "${CODON_HOST_CONSTANTS_C}"
  COMMAND ${Python3_EXECUTABLE} "${CODON_HOST_CONSTANTS_SCRIPT}"
          --output "${CODON_HOST_CONSTANTS_C}"
  DEPENDS "${CODON_HOST_CONSTANTS_SCRIPT}"
  COMMENT "Generating host constants probe source"
  VERBATIM
)

add_executable(host_constants_gen "${CODON_HOST_CONSTANTS_C}")

add_custom_command(
  OUTPUT "${CODON_HOST_CONSTANTS_FILE}"
  COMMAND ${CMAKE_COMMAND} -E make_directory
          "${CMAKE_BINARY_DIR}/stdlib/internal/generated"
  COMMAND $<TARGET_FILE:host_constants_gen> "${CODON_HOST_CONSTANTS_FILE}"
  DEPENDS host_constants_gen
  COMMENT "Generating host C header constants (static.const)"
  VERBATIM
)

add_custom_target(host_constants DEPENDS "${CODON_HOST_CONSTANTS_FILE}")
