add_library(conference-server-lib STATIC server.cpp room_manager.cpp)
target_link_libraries(conference-server-lib PUBLIC conference-common)
target_include_directories(conference-server-lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

add_executable(conference-server main.cpp)
target_link_libraries(conference-server PRIVATE conference-server-lib)
