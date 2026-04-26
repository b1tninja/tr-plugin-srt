add_library(srt_plugin MODULE srt_plugin.cc)

target_include_directories(srt_plugin PRIVATE
  "${TRUNK_RECORDER_DIR}/trunk-recorder"
  "${TRUNK_RECORDER_DIR}/lib"
)

target_compile_definitions(srt_plugin PRIVATE BOOST_ALL_DYN_LINK)

target_link_libraries(srt_plugin PRIVATE
  CURL::libcurl
  Boost::log
  Boost::log_setup
  Boost::thread
  Boost::filesystem
)

if (WIN32)
  target_compile_definitions(srt_plugin PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

set_target_properties(srt_plugin PROPERTIES OUTPUT_NAME "tr_plugin_srt")
