cmake_minimum_required(VERSION 3.16)

# macOS: universal binary (Apple Silicon + Intel), macOS 13+. Must be set before project().
if(APPLE)
  set(CMAKE_OSX_DEPLOYMENT_TARGET "13.0" CACHE STRING "Minimum macOS version")
  if(NOT CMAKE_OSX_ARCHITECTURES)
    set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64" CACHE STRING "Build architectures")
  endif()
endif()

project(tci-bridge VERSION 1.0.3 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

find_package(Threads REQUIRED)

add_executable(tci-bridge
  src/main.cpp
  src/log.cpp
  src/util.cpp
  src/config.cpp
  src/platform.cpp
  src/process.cpp
  src/server.cpp
  src/rig.cpp
  src/audio.cpp
  src/tci.cpp
  src/webui.cpp
)

target_compile_options(tci-bridge PRIVATE -Wall -Wextra)
target_compile_definitions(tci-bridge PRIVATE TCI_BRIDGE_VERSION="${PROJECT_VERSION}")
target_link_libraries(tci-bridge PRIVATE Threads::Threads)

if(APPLE)
  target_link_libraries(tci-bridge PRIVATE
    "-framework CoreAudio"
    "-framework AudioUnit"
    "-framework CoreFoundation"
  )
endif()

install(TARGETS tci-bridge RUNTIME DESTINATION bin)
