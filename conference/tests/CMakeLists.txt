# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Ivan Stoev
#
# This file is part of VideoServer.
#
# VideoServer is free software: you can redistribute it and/or modify it under
# the terms of the GNU General Public License as published by the Free Software
# Foundation, either version 3 of the License, or (at your option) any later
# version.
#
# VideoServer is distributed in the hope that it will be useful, but WITHOUT
# ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
# FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License along with
# VideoServer. If not, see <https://www.gnu.org/licenses/>.

# Unit tests. Each unit under test has its own executable that links
# conference-common and uses the dependency-free harness test_support.hpp.

# Client-only builds (Windows): the tests that need no server, no Linux-only
# tools and no media devices; run with wine (scripts/win/run_tests.sh).
if(CONF_CLIENT_ONLY)
  foreach(_t test_protocol test_frame test_message test_tls test_validation
             test_net test_dtls_policy test_webrtc_peer)
    add_executable(${_t} ${_t}.cpp)
    target_link_libraries(${_t} PRIVATE conference-common)
  endforeach()
  if(WIN32)
    add_executable(test_win_paths test_win_paths.cpp)
    target_link_libraries(test_win_paths PRIVATE conference-client-lib)
  endif()
  return()
endif()

add_executable(test_protocol test_protocol.cpp)
target_link_libraries(test_protocol PRIVATE conference-common)

add_executable(test_frame test_frame.cpp)
target_link_libraries(test_frame PRIVATE conference-common)

add_executable(test_message test_message.cpp)
target_link_libraries(test_message PRIVATE conference-common)

add_executable(test_tls test_tls.cpp)
target_link_libraries(test_tls PRIVATE conference-common)

add_executable(test_validation test_validation.cpp)
target_link_libraries(test_validation PRIVATE conference-common)

add_executable(test_sqlite test_sqlite.cpp)
target_link_libraries(test_sqlite PRIVATE conference-common)
target_compile_definitions(test_sqlite PRIVATE
  CONF_TEST_SCHEMA_PATH="${CMAKE_SOURCE_DIR}/database/schema.sql")

add_executable(test_thread_pool test_thread_pool.cpp)
target_link_libraries(test_thread_pool PRIVATE conference-common)

add_executable(test_settings test_settings.cpp)
target_link_libraries(test_settings PRIVATE conference-common)
target_compile_definitions(test_settings PRIVATE
  CONF_TEST_SCHEMA_PATH="${CMAKE_SOURCE_DIR}/database/schema.sql")

add_executable(test_net test_net.cpp)
target_link_libraries(test_net PRIVATE conference-common)

add_executable(test_dtls_policy test_dtls_policy.cpp)
target_link_libraries(test_dtls_policy PRIVATE conference-common)

add_executable(test_webrtc_peer test_webrtc_peer.cpp)
target_link_libraries(test_webrtc_peer PRIVATE conference-common)

add_executable(test_mixminus test_mixminus.cpp)
target_link_libraries(test_mixminus PRIVATE conference-common)

add_executable(test_chat test_chat.cpp)
target_link_libraries(test_chat PRIVATE conference-client-lib)
target_compile_definitions(test_chat PRIVATE
  CONF_TEST_SCRIPTS_DIR="${CMAKE_SOURCE_DIR}/scripts")

add_executable(test_password test_password.cpp)
target_link_libraries(test_password PRIVATE conference-common)

add_executable(test_web_login test_web_login.cpp)
target_link_libraries(test_web_login PRIVATE
  conference-server-lib
  conference-client-lib)
target_compile_definitions(test_web_login PRIVATE
  CONF_TEST_SCHEMA_PATH="${CMAKE_SOURCE_DIR}/database/schema.sql")

add_executable(test_web_chat test_web_chat.cpp)
target_link_libraries(test_web_chat PRIVATE
  conference-server-lib
  conference-client-lib)
target_compile_definitions(test_web_chat PRIVATE
  CONF_TEST_SCRIPTS_DIR="${CMAKE_SOURCE_DIR}/scripts"
  CONF_TEST_SCHEMA_PATH="${CMAKE_SOURCE_DIR}/database/schema.sql")

add_executable(test_video_channels test_video_channels.cpp)
target_link_libraries(test_video_channels PRIVATE conference-common)

add_executable(test_room_compositor test_room_compositor.cpp)
target_link_libraries(test_room_compositor PRIVATE conference-common)

add_executable(test_gst_retire test_gst_retire.cpp)
target_link_libraries(test_gst_retire PRIVATE conference-common)

add_executable(test_compositor_camera_teardown test_compositor_camera_teardown.cpp)
target_link_libraries(test_compositor_camera_teardown PRIVATE conference-common)

add_executable(test_compositor_stalled_viewer test_compositor_stalled_viewer.cpp)
target_link_libraries(test_compositor_stalled_viewer PRIVATE conference-common)

add_executable(test_echo_mixer test_echo_mixer.cpp)
target_link_libraries(test_echo_mixer PRIVATE conference-common)

# Manual measurement tool (not a test): run `build/tests/measure_media N`.
add_executable(measure_media measure_media.cpp)
target_link_libraries(measure_media PRIVATE conference-common)

add_executable(test_client_settings test_client_settings.cpp)
target_link_libraries(test_client_settings PRIVATE conference-client-lib)

add_executable(test_server_client test_server_client.cpp)
target_link_libraries(test_server_client PRIVATE
  conference-server-lib
  conference-client-lib)
target_compile_definitions(test_server_client PRIVATE
  CONF_TEST_SCHEMA_PATH="${CMAKE_SOURCE_DIR}/database/schema.sql")

add_executable(test_server_client_media test_server_client_media.cpp)
target_link_libraries(test_server_client_media PRIVATE
  conference-server-lib
  conference-client-lib)
target_compile_definitions(test_server_client_media PRIVATE
  CONF_TEST_SCHEMA_PATH="${CMAKE_SOURCE_DIR}/database/schema.sql")

add_executable(test_rooms test_rooms.cpp)
target_link_libraries(test_rooms PRIVATE
  conference-server-lib
  conference-client-lib)
target_compile_definitions(test_rooms PRIVATE
  CONF_TEST_SCHEMA_PATH="${CMAKE_SOURCE_DIR}/database/schema.sql")

add_executable(test_room_mixminus test_room_mixminus.cpp)
target_link_libraries(test_room_mixminus PRIVATE
  conference-server-lib
  conference-client-lib)
target_compile_definitions(test_room_mixminus PRIVATE
  CONF_TEST_SCHEMA_PATH="${CMAKE_SOURCE_DIR}/database/schema.sql")

add_executable(test_camera test_camera.cpp)
target_link_libraries(test_camera PRIVATE
  conference-server-lib
  conference-client-lib)
target_compile_definitions(test_camera PRIVATE
  CONF_TEST_SCHEMA_PATH="${CMAKE_SOURCE_DIR}/database/schema.sql")

add_executable(test_screen_share test_screen_share.cpp)
target_link_libraries(test_screen_share PRIVATE
  conference-server-lib
  conference-client-lib)
target_compile_definitions(test_screen_share PRIVATE
  CONF_TEST_SCHEMA_PATH="${CMAKE_SOURCE_DIR}/database/schema.sql")

add_executable(test_room_mute test_room_mute.cpp)
target_link_libraries(test_room_mute PRIVATE
  conference-server-lib
  conference-client-lib)
target_compile_definitions(test_room_mute PRIVATE
  CONF_TEST_SCHEMA_PATH="${CMAKE_SOURCE_DIR}/database/schema.sql")

add_executable(test_room_isolation test_room_isolation.cpp)
target_link_libraries(test_room_isolation PRIVATE
  conference-server-lib
  conference-client-lib)
target_compile_definitions(test_room_isolation PRIVATE
  CONF_TEST_SCHEMA_PATH="${CMAKE_SOURCE_DIR}/database/schema.sql")

add_executable(test_rejoin test_rejoin.cpp)
target_link_libraries(test_rejoin PRIVATE
  conference-server-lib
  conference-client-lib)
target_compile_definitions(test_rejoin PRIVATE
  CONF_TEST_SCHEMA_PATH="${CMAKE_SOURCE_DIR}/database/schema.sql")

add_executable(test_video test_video.cpp)
target_link_libraries(test_video PRIVATE conference-common)

add_executable(test_sfu test_sfu.cpp)
target_link_libraries(test_sfu PRIVATE conference-common)

add_executable(test_presenter test_presenter.cpp)
target_link_libraries(test_presenter PRIVATE
  conference-server-lib
  conference-client-lib)
target_compile_definitions(test_presenter PRIVATE
  CONF_TEST_SCHEMA_PATH="${CMAKE_SOURCE_DIR}/database/schema.sql")

add_test(NAME protocol COMMAND test_protocol)
add_test(NAME frame COMMAND test_frame)
add_test(NAME client_settings COMMAND test_client_settings)
add_test(NAME message COMMAND test_message)
add_test(NAME tls COMMAND test_tls)
add_test(NAME validation COMMAND test_validation)
add_test(NAME sqlite COMMAND test_sqlite)
add_test(NAME thread_pool COMMAND test_thread_pool)
add_test(NAME settings COMMAND test_settings)
add_test(NAME net COMMAND test_net)
add_test(NAME webrtc_peer COMMAND test_webrtc_peer)
add_test(NAME dtls_policy COMMAND test_dtls_policy)
add_test(NAME mixminus COMMAND test_mixminus)
add_test(NAME echo_mixer COMMAND test_echo_mixer)
add_test(NAME video_channels COMMAND test_video_channels)
add_test(NAME room_compositor COMMAND test_room_compositor)
add_test(NAME gst_retire COMMAND test_gst_retire)
set_tests_properties(gst_retire PROPERTIES TIMEOUT 60)
add_test(NAME compositor_camera_teardown COMMAND test_compositor_camera_teardown)
set_tests_properties(compositor_camera_teardown PROPERTIES TIMEOUT 90)
add_test(NAME compositor_stalled_viewer COMMAND test_compositor_stalled_viewer)
set_tests_properties(compositor_stalled_viewer PROPERTIES TIMEOUT 60)
add_test(NAME screen_share COMMAND test_screen_share)
add_test(NAME camera COMMAND test_camera)
set_tests_properties(camera PROPERTIES TIMEOUT 120)
set_tests_properties(screen_share PROPERTIES TIMEOUT 120)
# Needs a prosody binary; exits 77 (skipped) without one.
add_test(NAME chat COMMAND test_chat)
set_tests_properties(chat PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
# Web client chat forwarded to Prosody's loopback WebSocket; needs prosody.
add_test(NAME password COMMAND test_password)
add_test(NAME web_login COMMAND test_web_login)
set_tests_properties(web_login PROPERTIES TIMEOUT 120)
add_test(NAME web_chat COMMAND test_web_chat)
set_tests_properties(web_chat PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
add_test(NAME server_client COMMAND test_server_client)
add_test(NAME server_client_media COMMAND test_server_client_media)
add_test(NAME rooms COMMAND test_rooms)
add_test(NAME room_mixminus COMMAND test_room_mixminus)
add_test(NAME room_mute COMMAND test_room_mute)
add_test(NAME room_isolation COMMAND test_room_isolation)
add_test(NAME rejoin COMMAND test_rejoin)
add_test(NAME video COMMAND test_video)
add_test(NAME sfu COMMAND test_sfu)
add_test(NAME presenter COMMAND test_presenter)

add_test(NAME admin_cli_smoke
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/cli_smoke.sh
          $<TARGET_FILE:conference-admin>
          ${CMAKE_SOURCE_DIR}/database/schema.sql)
