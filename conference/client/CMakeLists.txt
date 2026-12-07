add_library(conference-client-lib STATIC client.cpp client_settings.cpp)
target_link_libraries(conference-client-lib PUBLIC conference-common)
target_include_directories(conference-client-lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

add_executable(conference-client main.cpp)
target_link_libraries(conference-client PRIVATE conference-client-lib)
target_compile_definitions(conference-client PRIVATE
  CONF_CLIENT_SERVER_IP="${CONF_CLIENT_SERVER_IP}"
  CONF_CLIENT_PORT="${CONF_CLIENT_PORT}"
  CONF_CLIENT_PIN="${CONF_CLIENT_PIN}"
  CONF_CLIENT_NAME="${CONF_CLIENT_NAME}"
  CONF_CLIENT_CERT="${CONF_CLIENT_CERT}"
  CONF_CLIENT_KEY="${CONF_CLIENT_KEY}"
  CONF_CLIENT_AUDIO_SOURCE="${CONF_CLIENT_AUDIO_SOURCE}"
  CONF_CLIENT_AUDIO_SINK="${CONF_CLIENT_AUDIO_SINK}")

# Qt5 GUI client (M5). Optional; skipped when Qt5 Widgets is unavailable.
if(Qt5_FOUND)
  add_executable(conference-client-gui gui_main.cpp gui_client.cpp)
  set_target_properties(conference-client-gui PROPERTIES AUTOMOC ON)
  target_link_libraries(conference-client-gui PRIVATE
    conference-client-lib
    Qt5::Widgets)
  target_compile_definitions(conference-client-gui PRIVATE
    CONF_CLIENT_SERVER_IP="${CONF_CLIENT_SERVER_IP}"
    CONF_CLIENT_PORT="${CONF_CLIENT_PORT}"
    CONF_CLIENT_PIN="${CONF_CLIENT_PIN}"
    CONF_CLIENT_NAME="${CONF_CLIENT_NAME}"
    CONF_CLIENT_CERT="${CONF_CLIENT_CERT}"
    CONF_CLIENT_KEY="${CONF_CLIENT_KEY}"
    CONF_CLIENT_AUDIO_SOURCE="${CONF_CLIENT_AUDIO_SOURCE}"
    CONF_CLIENT_AUDIO_SINK="${CONF_CLIENT_AUDIO_SINK}")
endif()
