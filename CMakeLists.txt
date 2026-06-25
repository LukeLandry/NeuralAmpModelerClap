cmake_minimum_required(VERSION 3.24)

project(NeuralAmpModelerClap VERSION 0.1.0 LANGUAGES CXX)

include(FetchContent)

if(POLICY CMP0169)
  cmake_policy(SET CMP0169 OLD)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(NAM_CLAP_REQUIRE_GUI "Require the model-selection GUI to be built" ON)

set(CLAP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
  clap
  GIT_REPOSITORY https://github.com/free-audio/clap.git
  GIT_TAG main
  GIT_SHALLOW TRUE
)
FetchContent_Populate(clap)

FetchContent_Declare(
  nam_core
  GIT_REPOSITORY https://github.com/LukeLandry/NeuralAmpModelerCore.git
  GIT_TAG main
  GIT_SHALLOW TRUE
  GIT_SUBMODULES
    Dependencies/eigen
    Dependencies/AudioDSPTools
  GIT_SUBMODULES_RECURSE TRUE
)

FetchContent_GetProperties(nam_core)
if(NOT nam_core_POPULATED)
  FetchContent_Populate(nam_core)
endif()

file(GLOB_RECURSE NAM_CORE_SOURCES CONFIGURE_DEPENDS
  "${nam_core_SOURCE_DIR}/NAM/*.cpp"
)

add_library(NAMCore OBJECT ${NAM_CORE_SOURCES})
target_compile_features(NAMCore PUBLIC cxx_std_20)
set_target_properties(NAMCore PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_definitions(NAMCore PUBLIC
  NAM_ENABLE_A2_FAST
  NAM_SAMPLE_FLOAT
)
target_include_directories(NAMCore PUBLIC
  "${nam_core_SOURCE_DIR}"
  "${nam_core_SOURCE_DIR}/NAM"
  "${nam_core_SOURCE_DIR}/Dependencies/nlohmann"
  "${nam_core_SOURCE_DIR}/Dependencies/eigen"
  "${nam_core_SOURCE_DIR}/Dependencies/AudioDSPTools"
  "${nam_core_SOURCE_DIR}/Dependencies/AudioDSPTools/dsp"
  "${nam_core_SOURCE_DIR}/Dependencies/AudioDSPTools/Dependencies/nlohmann"
)

add_library(NeuralAmpModelerClap SHARED
  src/Entry.cpp
  src/Plugin.cpp
  src/Plugin.hpp
  $<TARGET_OBJECTS:NAMCore>
)
target_compile_features(NeuralAmpModelerClap PRIVATE cxx_std_20)
target_compile_definitions(NeuralAmpModelerClap PRIVATE NAM_SAMPLE_FLOAT)
target_include_directories(NeuralAmpModelerClap PRIVATE
  src
  "${clap_SOURCE_DIR}/include"
  "${nam_core_SOURCE_DIR}"
  "${nam_core_SOURCE_DIR}/NAM"
  "${nam_core_SOURCE_DIR}/Dependencies/nlohmann"
  "${nam_core_SOURCE_DIR}/Dependencies/eigen"
)
find_package(Threads REQUIRED)
target_link_libraries(NeuralAmpModelerClap PRIVATE Threads::Threads)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  if(NAM_CLAP_REQUIRE_GUI)
    find_package(X11 REQUIRED)
  else()
    find_package(X11 QUIET)
  endif()
  if(X11_FOUND)
    target_compile_definitions(NeuralAmpModelerClap PRIVATE NAM_CLAP_ENABLE_X11_GUI)
    target_link_libraries(NeuralAmpModelerClap PRIVATE X11::X11)
  elseif(NAM_CLAP_REQUIRE_GUI)
    message(FATAL_ERROR "The model-selection GUI requires X11 development files on Linux. Install libx11-dev or configure with -DNAM_CLAP_REQUIRE_GUI=OFF for a headless build.")
  endif()
endif()
set_target_properties(NeuralAmpModelerClap PROPERTIES
  OUTPUT_NAME NeuralAmpModelerClap
  PREFIX ""
  SUFFIX ".clap"
)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  target_link_libraries(NeuralAmpModelerClap PRIVATE stdc++fs)
endif()
