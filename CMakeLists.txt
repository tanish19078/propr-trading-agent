cmake_minimum_required(VERSION 3.22)
project(quicktrade CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(QUICKTRADE_WERROR "Treat warnings as errors" OFF)
option(QUICKTRADE_NATIVE_ARCH "Enable -march=native in Release builds" ON)
option(QUICKTRADE_LTO "Enable link-time optimization in Release builds" ON)
option(QUICKTRADE_SANITIZERS "Enable ASan/UBSan in Debug builds on non-MinGW toolchains" ON)
option(QUICKTRADE_ENABLE_HYPERLIQUID "Build optional Hyperliquid Perps live OrderExecutor" ON)
option(QUICKTRADE_ENABLE_CONTROL "Build optional local HTTP control plane and web dashboard" ON)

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
  set(SQLITECPP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(SQLITECPP_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(SQLITECPP_INTERNAL_SQLITE OFF CACHE BOOL "" FORCE)
  set(SQLITE_ENABLE_COLUMN_METADATA OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(SQLiteCpp
    GIT_REPOSITORY https://github.com/SRombauts/SQLiteCpp.git
    GIT_TAG 3.3.2
    GIT_SHALLOW ON
    GIT_SUBMODULES "")
  FetchContent_MakeAvailable(SQLiteCpp)
endif()

find_package(unofficial-concurrentqueue CONFIG QUIET)
if(NOT TARGET unofficial::concurrentqueue::concurrentqueue)
  FetchContent_Declare(concurrentqueue
    GIT_REPOSITORY https://github.com/cameron314/concurrentqueue.git
    GIT_TAG v1.0.4
    GIT_SHALLOW ON)
  FetchContent_MakeAvailable(concurrentqueue)
  if(NOT TARGET unofficial::concurrentqueue::concurrentqueue)
    add_library(_quicktrade_concurrentqueue INTERFACE)
    target_include_directories(_quicktrade_concurrentqueue INTERFACE
      ${concurrentqueue_SOURCE_DIR})
    add_library(unofficial::concurrentqueue::concurrentqueue ALIAS
      _quicktrade_concurrentqueue)
  endif()
endif()

# Apply strict warnings and optimization flags to all project targets (after FetchContent deps).
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  add_compile_options(
    -Wall -Wextra
    -Wno-unused-parameter
    -Wno-missing-field-initializers
  )
  if(QUICKTRADE_WERROR)
    add_compile_options(-Werror)
  endif()
  if(CMAKE_BUILD_TYPE STREQUAL "Release")
    add_compile_options(-fno-math-errno)
    if(QUICKTRADE_NATIVE_ARCH)
      add_compile_options(-march=native)
    endif()
  endif()
  if(CMAKE_BUILD_TYPE STREQUAL "Debug" AND QUICKTRADE_SANITIZERS AND NOT MINGW)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
  endif()
endif()

add_library(quicktrade_iface INTERFACE)
target_include_directories(quicktrade_iface INTERFACE ${CMAKE_SOURCE_DIR}/engine/include)
target_link_libraries(quicktrade_iface INTERFACE
  nlohmann_json::nlohmann_json
  fmt::fmt
  unofficial::concurrentqueue::concurrentqueue
)

file(GLOB_RECURSE QUICKTRADE_CORE_SRC CONFIGURE_DEPENDS
  engine/src/*.cpp
  engine/strategies/*.cpp
)

add_library(quicktrade_core STATIC ${QUICKTRADE_CORE_SRC})
target_link_libraries(quicktrade_core
  PUBLIC
    quicktrade_iface
    spdlog::spdlog
  PRIVATE
    yaml-cpp::yaml-cpp
    SQLiteCpp
    unofficial::concurrentqueue::concurrentqueue
)

# Optional live exchange adapter (layered on top of quicktrade_core; core remains zero-network-dep).
set(QUICKTRADE_HYPERLIQUID_ENABLED OFF)
if(QUICKTRADE_ENABLE_HYPERLIQUID)
  find_package(CURL QUIET)
  find_package(OpenSSL QUIET)
  if(CURL_FOUND AND OpenSSL_FOUND)
    file(GLOB QUICKTRADE_HYPERLIQUID_SRC CONFIGURE_DEPENDS adapters/hyperliquid/src/*.cpp)
    if(QUICKTRADE_HYPERLIQUID_SRC)
      add_library(quicktrade_hyperliquid STATIC ${QUICKTRADE_HYPERLIQUID_SRC})
      target_include_directories(quicktrade_hyperliquid PUBLIC
        ${CMAKE_SOURCE_DIR}/adapters/hyperliquid/include)
      target_link_libraries(quicktrade_hyperliquid
        PUBLIC
          quicktrade_core
        PRIVATE
          CURL::libcurl
          OpenSSL::SSL
          OpenSSL::Crypto
      )
      if(WIN32)
        target_link_libraries(quicktrade_hyperliquid PRIVATE ws2_32 crypt32)
      endif()
      set(QUICKTRADE_HYPERLIQUID_ENABLED ON)
      message(STATUS "Hyperliquid live OrderExecutor enabled (CURL + OpenSSL found)")
    endif()
  else()
    message(STATUS "Hyperliquid live OrderExecutor skipped (CURL_FOUND=${CURL_FOUND}, OpenSSL_FOUND=${OpenSSL_FOUND})")
  endif()
endif()

# Optional local HTTP control plane + embedded one-click dashboard (zero extra dependencies).
if(QUICKTRADE_ENABLE_CONTROL)
  file(GLOB QUICKTRADE_CONTROL_SRC CONFIGURE_DEPENDS adapters/control/src/*.cpp)
  if(QUICKTRADE_CONTROL_SRC)
    add_library(quicktrade_control STATIC ${QUICKTRADE_CONTROL_SRC})
    target_include_directories(quicktrade_control PUBLIC
      ${CMAKE_SOURCE_DIR}/adapters/control/include)
    target_link_libraries(quicktrade_control PUBLIC quicktrade_core)
    if(TARGET quicktrade_hyperliquid)
      target_link_libraries(quicktrade_control PRIVATE quicktrade_hyperliquid)
      target_compile_definitions(quicktrade_control PRIVATE QUICKTRADE_HAS_HYPERLIQUID=1)
    endif()
    if(WIN32)
      target_link_libraries(quicktrade_control PRIVATE ws2_32)
    endif()
    message(STATUS "Local HTTP control plane enabled (--serve)")
  endif()
endif()

add_subdirectory(apps/agent)
add_subdirectory(apps/backtest)

if(CMAKE_BUILD_TYPE STREQUAL "Release" AND QUICKTRADE_LTO)
  include(CheckIPOSupported)
  check_ipo_supported(RESULT QUICKTRADE_IPO_OK OUTPUT QUICKTRADE_IPO_ERR)
  if(QUICKTRADE_IPO_OK)
    set(QUICKTRADE_LTO_TARGETS quicktrade_core quicktrade_agent quicktrade_backtest)
    if(TARGET quicktrade_hyperliquid)
      list(APPEND QUICKTRADE_LTO_TARGETS quicktrade_hyperliquid)
    endif()
    if(TARGET quicktrade_control)
      list(APPEND QUICKTRADE_LTO_TARGETS quicktrade_control)
    endif()
    set_target_properties(${QUICKTRADE_LTO_TARGETS}
      PROPERTIES INTERPROCEDURAL_OPTIMIZATION TRUE)
  endif()
endif()

enable_testing()
add_subdirectory(tests)
