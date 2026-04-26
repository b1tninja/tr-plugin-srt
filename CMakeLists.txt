cmake_minimum_required(VERSION 3.15)
project(tr_plugin_srt LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(TRUNK_RECORDER_DIR "Path to trunk-recorder repo" "${CMAKE_CURRENT_LIST_DIR}/../trunk-recorder")

find_package(CURL REQUIRED)

# BOOST_LOG_TRIVIAL / boost/log needs these; must match shared Boost on the system (see -DBOOST_ALL_DYN_LINK).
# CONFIG avoids deprecated FindBoost (CMake 3.30+ / CMP0167).
find_package(Boost CONFIG REQUIRED COMPONENTS log log_setup thread filesystem)

add_subdirectory(srt_plugin)
