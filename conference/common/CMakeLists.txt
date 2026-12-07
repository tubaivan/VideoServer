add_library(conference-common STATIC
  version.cpp
  sqlite.cpp
  schema.cpp
  validation.cpp
  frame.cpp
  message.cpp
  tls.cpp
  tls_transport.cpp
  net.cpp
  thread_pool.cpp
  settings.cpp
  async_tls.cpp
  media/gst_runtime.cpp
  media/webrtc_peer.cpp
  media/pcm_mixer.cpp
  media/dtls_policy.cpp
)

target_include_directories(conference-common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(conference-common
  PUBLIC
    OpenSSL::SSL
    OpenSSL::Crypto
    SQLite::SQLite3
    Threads::Threads
)

if(NLOHMANN_JSON_INCLUDE_DIR)
  target_include_directories(conference-common PUBLIC ${NLOHMANN_JSON_INCLUDE_DIR})
  target_compile_definitions(conference-common PUBLIC CONF_HAS_NLOHMANN_JSON=1)
endif()

if(Boost_FOUND)
  target_include_directories(conference-common PUBLIC ${Boost_INCLUDE_DIRS})
  target_compile_definitions(conference-common PUBLIC CONF_HAS_BOOST=1)
endif()

if(TARGET Boost::program_options)
  target_link_libraries(conference-common PUBLIC Boost::program_options)
endif()

# GStreamer (required for the media layer: webrtcbin, sdp, appsink).
if(GST_WEBRTC_FOUND AND GST_SDP_FOUND)
  target_link_libraries(conference-common PUBLIC
    PkgConfig::GST_CORE
    PkgConfig::GST_APP
    PkgConfig::GST_WEBRTC
    PkgConfig::GST_SDP)
endif()

# Media-plane DTLS policy (no elliptic curves): every executable that links
# conference-common exports SSL_CTX_set_cipher_list so GStreamer's dtls plugin
# binds to the hook in media/dtls_policy.cpp. dlsym needs libdl on older glibc.
target_link_libraries(conference-common PUBLIC ${CMAKE_DL_LIBS})
target_link_options(conference-common INTERFACE
  "LINKER:--dynamic-list=${CMAKE_CURRENT_SOURCE_DIR}/media/dtls_policy.dynlist")
