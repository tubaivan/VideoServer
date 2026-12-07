add_executable(conference-admin main.cpp)

target_link_libraries(conference-admin PRIVATE conference-common)

# Compiled-in path to the migration schema, overridable at runtime with --schema.
target_compile_definitions(conference-admin PRIVATE
  CONF_SCHEMA_PATH="${CMAKE_SOURCE_DIR}/database/schema.sql")
