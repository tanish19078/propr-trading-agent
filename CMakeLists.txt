cmake_minimum_required(VERSION 3.22)
project(propr_agent CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(PROPR_WERROR "Treat warnings as errors" OFF)
option(PROPR_NATIVE_ARCH "Enable -march=native in Release builds" ON)
option(PROPR_LTO "Enable link-time optimization in Release builds" ON)
option(PROPR_ENABLE_HYPERLIQUID "Build optional Hyperliquid Perps live OrderExecutor" ON)
option(PROPR_ENABLE_CONTROL "Build optional local HTTP control plane and web dashboard" ON)

# --- Dependencies (zero network libraries required for the core system) ------

include(FetchContent)
set(FETCHCONTENT_QUIET OFF)

find_package(nlohmann_json CONFIG REQUIRED)
find_package(yaml-cpp CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)
find_package(fmt CONFIG REQUIRED)
find_package(GTest REQUIRED)

find_package(SQLiteCpp CONFIG QUIET)
if(NOT SQLiteCpp_FOUND)
  set(SQLITECPP_RUN_CPPLINT OFF CACHE BOOL "" FORCE)
  set(SQLITECPP_RUN_CPPCHECK OFF CACHE BOOL "" FORCE)
  set(SQLITECPP_INTERNAL_SQLITE OFF CACHE BOOL "" FORCE)
  set(SQLITE_ENABLE_COLUMN_METADATA OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(SQLiteCpp
    GIT_REPOSITORY https://github.com/SRombauts/SQLiteCpp.git
    GIT_TAG 3.3.2
    GIT_SHALLOW ON)
  FetchContent_MakeAvailable(SQLiteCpp)
endif()

FetchContent_Declare(concurrentqueue
  GIT_REPOSITORY https://github.com/cameron314/concurrentqueue.git
  GIT_TAG v1.0.4
  GIT_SHALLOW ON)
FetchContent_MakeAvailable(concurrentqueue)
if(NOT TARGET unofficial::concurrentqueue::concurrentqueue)
  add_library(_propr_concurrentqueue INTERFACE)
  target_include_directories(_propr_concurrentqueue INTERFACE
    ${concurrentqueue_SOURCE_DIR})
  add_library(unofficial::concurrentqueue::concurrentqueue ALIAS
    _propr_concurrentqueue)
endif()

# Apply strict warnings and optimization flags to all project targets (after FetchContent deps).
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  add_compile_options(
    -Wall -Wextra
    -Wno-unused-parameter
    -Wno-missing-field-initializers
  )
  if(PROPR_WERROR)
    add_compile_options(-Werror)
  endif()
  if(CMAKE_BUILD_TYPE STREQUAL "Release" AND PROPR_NATIVE_ARCH)
    add_compile_options(-O3 -march=native -fno-math-errno)
  endif()
  if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
  endif()
endif()

add_library(propr_iface INTERFACE)
target_include_directories(propr_iface INTERFACE ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(propr_iface INTERFACE
  nlohmann_json::nlohmann_json
  fmt::fmt
  unofficial::concurrentqueue::concurrentqueue
)

file(GLOB_RECURSE PROPR_CORE_SRC CONFIGURE_DEPENDS
  src/core/*.cpp
  src/account/*.cpp
  src/risk/*.cpp
  src/exec/*.cpp
  src/strategy/*.cpp
  src/persist/*.cpp
  src/config/*.cpp
  src/log/*.cpp
  src/app/*.cpp
  src/schemas/*.cpp
  src/sim/*.cpp
  strategies/*/*.cpp
)

add_library(propr_core STATIC ${PROPR_CORE_SRC})
target_link_libraries(propr_core
  PUBLIC
    propr_iface
    spdlog::spdlog
  PRIVATE
    yaml-cpp::yaml-cpp
    SQLiteCpp
    unofficial::concurrentqueue::concurrentqueue
)

# Optional live exchange adapter (layered on top of propr_core; core remains zero-network-dep).
set(PROPR_HYPERLIQUID_ENABLED OFF)
if(PROPR_ENABLE_HYPERLIQUID)
  find_package(CURL QUIET)
  find_package(OpenSSL QUIET)
  if(CURL_FOUND AND OpenSSL_FOUND)
    file(GLOB PROPR_HYPERLIQUID_SRC CONFIGURE_DEPENDS src/venue/*.cpp)
    if(PROPR_HYPERLIQUID_SRC)
      add_library(propr_hyperliquid STATIC ${PROPR_HYPERLIQUID_SRC})
      target_link_libraries(propr_hyperliquid
        PUBLIC
          propr_core
        PRIVATE
          CURL::libcurl
          OpenSSL::SSL
          OpenSSL::Crypto
      )
      if(WIN32)
        target_link_libraries(propr_hyperliquid PRIVATE ws2_32 crypt32)
      endif()
      set(PROPR_HYPERLIQUID_ENABLED ON)
      message(STATUS "Hyperliquid live OrderExecutor enabled (CURL + OpenSSL found)")
    endif()
  else()
    message(STATUS "Hyperliquid live OrderExecutor skipped (CURL_FOUND=${CURL_FOUND}, OpenSSL_FOUND=${OpenSSL_FOUND})")
  endif()
endif()

# Optional local HTTP control plane + embedded one-click dashboard (zero extra dependencies).
if(PROPR_ENABLE_CONTROL)
  file(GLOB PROPR_CONTROL_SRC CONFIGURE_DEPENDS src/control/*.cpp)
  if(PROPR_CONTROL_SRC)
    add_library(propr_control STATIC ${PROPR_CONTROL_SRC})
    target_link_libraries(propr_control PUBLIC propr_core)
    if(TARGET propr_hyperliquid)
      target_link_libraries(propr_control PRIVATE propr_hyperliquid)
      target_compile_definitions(propr_control PRIVATE PROPR_HAS_HYPERLIQUID=1)
    endif()
    if(WIN32)
      target_link_libraries(propr_control PRIVATE ws2_32)
    endif()
    message(STATUS "Local HTTP control plane enabled (--serve)")
  endif()
endif()

add_subdirectory(app)
add_subdirectory(backtest)

if(CMAKE_BUILD_TYPE STREQUAL "Release" AND PROPR_LTO)
  include(CheckIPOSupported)
  check_ipo_supported(RESULT PROPR_IPO_OK OUTPUT PROPR_IPO_ERR)
  if(PROPR_IPO_OK)
    set(PROPR_LTO_TARGETS propr_core propr_agent propr_backtest)
    if(TARGET propr_hyperliquid)
      list(APPEND PROPR_LTO_TARGETS propr_hyperliquid)
    endif()
    if(TARGET propr_control)
      list(APPEND PROPR_LTO_TARGETS propr_control)
    endif()
    set_target_properties(${PROPR_LTO_TARGETS}
      PROPERTIES INTERPROCEDURAL_OPTIMIZATION TRUE)
  endif()
endif()

enable_testing()
add_subdirectory(tests)
