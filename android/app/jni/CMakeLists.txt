cmake_minimum_required(VERSION 3.22)
project(nfs3ps1_android C CXX)

# SDL3 from source first: the project's CMakeLists.txt links to SDL3::SDL3, which has to be there by then.
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../../../third_party/SDL" "${CMAKE_CURRENT_BINARY_DIR}/SDL")

# The project's own file, three levels up. On Android it makes libmain.so, which SDLActivity loads.
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../../.." "${CMAKE_CURRENT_BINARY_DIR}/nfs3ps1")
