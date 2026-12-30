cmake_minimum_required(VERSION 3.22)
project(transmission-lt LANGUAGES CXX)

# FetchContent: extracted files get extraction-time timestamps, so a
# changed URL always rebuilds (CMake 3.24+; older versions are silent).
if(POLICY CMP0135)
  cmake_policy(SET CMP0135 NEW)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)
FetchContent_Declare(
  nlohmann_json
  URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
  URL_HASH SHA256=d6c65aca6b1ed68e7a182f4757257b107ae403032760ed6ef121c9d55e81757d
)
FetchContent_MakeAvailable(nlohmann_json)

add_library(settings src/settings.cpp)
target_include_directories(settings PUBLIC src)
target_link_libraries(settings PUBLIC nlohmann_json::nlohmann_json)

add_executable(transmission-lt src/main.cpp)
target_link_libraries(transmission-lt PRIVATE settings)

enable_testing()
add_executable(settings_test tests/settings_test.cpp)
target_link_libraries(settings_test PRIVATE settings)
add_test(NAME settings_test COMMAND settings_test)

option(ENABLE_LIBTORRENT "Build with libtorrent-rasterbar via FetchContent" ON)

if(ENABLE_LIBTORRENT)
  # Static libs throughout: no DLL hunt at run time on MinGW, and
  # libtorrent's own BUILD_SHARED_LIBS default (ON) would otherwise
  # switch on. Respect an explicit -DBUILD_SHARED_LIBS=ON.
  if(NOT DEFINED CACHE{BUILD_SHARED_LIBS})
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build shared libraries" FORCE)
  endif()

  # --- Boost (header-only, via the superproject) ---------------------------
  # libtorrent 2.0.16 only links Boost::headers (plus Boost::system for
  # Boost < 1.69), so restrict the superproject to the libraries its
  # include/ and src/ actually use; BoostRoot scans their CMakeLists
  # for transitive dependencies. BOOST_ENABLE_COMPATIBILITY_TARGETS
  # makes Boost::headers aggregate the header-only libs instead of
  # being an empty interface.
  FetchContent_Declare(
    Boost
    URL https://github.com/boostorg/boost/releases/download/boost-1.88.0/boost-1.88.0-cmake.tar.xz
    URL_HASH SHA256=f48b48390380cfb94a629872346e3a81370dc498896f16019ade727ab72eb1ec
  )
  set(BOOST_INCLUDE_LIBRARIES
    asio assert bind config container_hash core crc date_time functional
    intrusive integer iterator logic move multi_index multiprecision
    optional pool predef range smart_ptr static_assert system
    throw_exception type_index type_traits utility variant variant2
    winapi)
  set(BOOST_ENABLE_COMPATIBILITY_TARGETS ON)
  set(BOOST_ENABLE_MPI OFF)
  set(BOOST_ENABLE_PYTHON OFF)
  FetchContent_MakeAvailable(Boost)
  # The superproject used via add_subdirectory defines Boost::headers
  # but no BoostConfig.cmake, and its headers live in
  # libs/*/include, not a flat boost/ tree FindBoost expects. Give
  # libtorrent's find_package(Boost) a tiny config file instead;
  # Boost::headers already aggregates the included libraries.
  set(_boost_config_dir ${CMAKE_CURRENT_BINARY_DIR}/boost-config)
  file(MAKE_DIRECTORY ${_boost_config_dir})
  file(WRITE ${_boost_config_dir}/BoostConfig.cmake
    "set(Boost_FOUND TRUE)\n"
    "set(Boost_MAJOR_VERSION 1)\n"
    "set(Boost_MINOR_VERSION 88)\n"
    "set(Boost_SUBMINOR_VERSION 0)\n"
    "set(Boost_VERSION_STRING \"1.88.0\")\n"
    "set(Boost_VERSION_MACRO 108800)\n"
    "set(Boost_VERSION 108800)\n"
    "set(Boost_INCLUDE_DIRS \"\")\n"
    "foreach(_c IN LISTS Boost_FIND_COMPONENTS)\n"
    "  set(Boost_${_c}_FOUND TRUE)\n"
    "  string(TOUPPER ${_c} _cu)\n"
    "  set(Boost_${_cu}_FOUND TRUE)\n"
    "  set(Boost_${_cu}_LIBRARY Boost::${_c})\n"
    "endforeach()\n"
    "set(Boost_LIBRARIES \"\")\n")
  set(Boost_DIR ${_boost_config_dir} CACHE PATH "" FORCE)
  unset(_boost_config_dir)
  # libtorrent's install(EXPORT LibtorrentRasterbarTargets) requires
  # every PUBLIC link target (Boost::headers and, transitively, all
  # header-only libs it aggregates) to be in an export set. Put all
  # boost_* targets that were actually added into that set.
  file(GLOB _boost_cmakes LIST_DIRECTORIES false
    "${Boost_SOURCE_DIR}/libs/*/CMakeLists.txt"
    "${Boost_SOURCE_DIR}/libs/numeric/*/CMakeLists.txt")
  foreach(_cml IN LISTS _boost_cmakes)
    get_filename_component(_libdir ${_cml} DIRECTORY)
    string(REPLACE "${Boost_SOURCE_DIR}/libs/" "" _rel ${_libdir})
    string(REPLACE "/" "_" _lib ${_rel})
    if(TARGET boost_${_lib})
      install(TARGETS boost_${_lib} EXPORT LibtorrentRasterbarTargets)
    endif()
    unset(_lib)
    unset(_rel)
    unset(_libdir)
  endforeach()
  unset(_boost_cmakes)

  # --- OpenSSL (optional) ---------------------------------------------------
  # Upstream OpenSSL ships no top-level CMakeLists (Perl Configure +
  # Makefile only), so on MinGW it is built as an ExternalProject
  # (mingw64, static, no-asm) with a fetched Strawberry Perl. When a
  # system OpenSSL is found, or the toolchain is not MinGW, skip the
  # fetch: libtorrent's find_package(OpenSSL) then either uses the
  # system one or falls back to its internal SHA1 (no HTTPS).
  option(LIBTORRENT_WITH_OPENSSL "Fetch and build OpenSSL for libtorrent" ON)

  if(LIBTORRENT_WITH_OPENSSL AND NOT TARGET OpenSSL::SSL)
    find_package(OpenSSL QUIET)
  endif()

  if(LIBTORRENT_WITH_OPENSSL AND NOT TARGET OpenSSL::SSL
      AND WIN32 AND CMAKE_GENERATOR MATCHES "MinGW Makefiles"
      AND CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    include(ExternalProject)

    FetchContent_Declare(
      openssl_src
      URL https://github.com/openssl/openssl/releases/download/openssl-3.5.10/openssl-3.5.10.tar.gz
      URL_HASH SHA256=809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
    )
    FetchContent_GetProperties(openssl_src)
    if(NOT openssl_src_POPULATED)
      FetchContent_Populate(openssl_src)
    endif()
    # FetchContent_Populate extracts into openssl_src_SOURCE_DIR, which
    # is the tarball's top-level dir (openssl-3.5.10/).
    set(OPENSSL_SRC_DIR ${openssl_src_SOURCE_DIR})

    # Strawberry Perl (portable zip; only perl/bin/perl.exe + its lib
    # are used, the bundled C compiler is ignored).
    FetchContent_Declare(
      strawberry_perl
      URL https://github.com/StrawberryPerl/Perl-Dist-Strawberry/releases/download/SP_54051_64bit/strawberry-perl-5.40.5.1-64bit-portable.zip
      URL_HASH SHA256=6619fe7eeef921ccddb4aac3972fb602a0c690a3074205b863ade998d7bc79a6
    )
    FetchContent_GetProperties(strawberry_perl)
    if(NOT strawberry_perl_POPULATED)
      FetchContent_Populate(strawberry_perl)
    endif()
    set(PERL_EXECUTABLE ${strawberry_perl_SOURCE_DIR}/perl/bin/perl.exe)

    # OpenSSL's Makefile needs Unix tools (rm/cp/mkdir/...) under
    # cmd.exe; borrow them from Git for Windows' usr/bin if present.
    set(OPENSSL_TOOLS_DIR ${CMAKE_CURRENT_BINARY_DIR}/_deps/openssl-tools)
    find_program(GIT_EXECUTABLE git)
    if(GIT_EXECUTABLE)
      get_filename_component(_git_dir ${GIT_EXECUTABLE} DIRECTORY)
      set(_git_usr_bin ${_git_dir}/../usr/bin)
      foreach(_tool rm.exe cp.exe mv.exe mkdir.exe rmdir.exe touch.exe
                    cat.exe sed.exe grep.exe tar.exe chmod.exe ln.exe test.exe
                    msys-2.0.dll msys-iconv-2.dll msys-intl-8.dll
                    msys-pcre2-8-0.dll)
        if(EXISTS ${_git_usr_bin}/${_tool})
          configure_file(${_git_usr_bin}/${_tool} ${OPENSSL_TOOLS_DIR}/${_tool} COPYONLY)
        endif()
      endforeach()
      unset(_git_dir)
      unset(_git_usr_bin)
    endif()

    # In-source build in its own binary dir: Configure generates
    # include/openssl/configuration.h and libssl.a/libcrypto.a there.
    # Use wrapper scripts instead of ENVIRONMENT_MODIFIED: on
    # "MinGW Makefiles" the PATH semicolons split into list entries
    # and the variables never reached the generated makefile.
    get_filename_component(_compiler_dir ${CMAKE_CXX_COMPILER} DIRECTORY)
    get_filename_component(_perl_dir ${PERL_EXECUTABLE} DIRECTORY)
    set(OPENSSL_BIN_DIR ${CMAKE_CURRENT_BINARY_DIR}/_deps/openssl-build)
    file(MAKE_DIRECTORY ${OPENSSL_BIN_DIR}/include/openssl)
    # Drop PATH entries containing sh.exe (e.g. Git's usr/bin): with
    # sh on PATH, mingw32-make runs recipes through it and collapses
    # the Makefile's backslash paths (..\openssl_src-src\util\...).
    # Without sh it uses cmd.exe, like the manual in-source build.
    set(_filtered_path "")
    set(_env_path_list "$ENV{PATH}")
    foreach(_entry IN LISTS _env_path_list)
      if(NOT EXISTS "${_entry}/sh.exe" AND NOT EXISTS "${_entry}/sh")
        string(APPEND _filtered_path "${_entry};")
      endif()
    endforeach()
    unset(_env_path_list)
    unset(_entry)
    set(OPENSSL_PATH "${_compiler_dir};${OPENSSL_TOOLS_DIR};${_perl_dir};${_filtered_path}")
    unset(_filtered_path)
    # The templates re-parse the value as a quoted string, so
    # double the backslashes from $ENV{PATH} (e.g. "\M" is invalid).
    string(REPLACE "\\" "\\\\" OPENSSL_PATH "${OPENSSL_PATH}")
    if(DEFINED CMAKE_BUILD_PARALLEL_LEVEL AND CMAKE_BUILD_PARALLEL_LEVEL)
      set(OPENSSL_JOBS ${CMAKE_BUILD_PARALLEL_LEVEL})
    else()
      set(OPENSSL_JOBS 4)
    endif()
    set(_openssl_configure_script ${CMAKE_CURRENT_BINARY_DIR}/_deps/openssl-configure.cmake)
    set(_openssl_build_script ${CMAKE_CURRENT_BINARY_DIR}/_deps/openssl-build.cmake)
    configure_file(cmake/openssl-configure.cmake.in ${_openssl_configure_script} @ONLY)
    configure_file(cmake/openssl-build.cmake.in ${_openssl_build_script} @ONLY)
    ExternalProject_Add(openssl-ep
      SOURCE_DIR ${OPENSSL_BIN_DIR}
      BINARY_DIR ${OPENSSL_BIN_DIR}
      DOWNLOAD_COMMAND ""
      CONFIGURE_COMMAND ${CMAKE_COMMAND} -P ${_openssl_configure_script}
      BUILD_COMMAND ${CMAKE_COMMAND} -P ${_openssl_build_script}
      INSTALL_COMMAND ""
      BUILD_BYPRODUCTS ${OPENSSL_BIN_DIR}/libssl.a ${OPENSSL_BIN_DIR}/libcrypto.a
    )
    # Generated headers (opensslv.h, configuration.h, ...) land in
    # the build dir, the rest (macros.h, ssl.h, ...) in the source
    # dir; build dir first so generated .h wins over .h.in templates.
    add_library(OpenSSL::Crypto STATIC IMPORTED GLOBAL)
    set_target_properties(OpenSSL::Crypto PROPERTIES
      IMPORTED_LOCATION ${OPENSSL_BIN_DIR}/libcrypto.a)
    target_include_directories(OpenSSL::Crypto INTERFACE
      ${OPENSSL_BIN_DIR}/include ${OPENSSL_SRC_DIR}/include)
    add_library(OpenSSL::SSL STATIC IMPORTED GLOBAL)
    set_target_properties(OpenSSL::SSL PROPERTIES
      IMPORTED_LOCATION ${OPENSSL_BIN_DIR}/libssl.a
      INTERFACE_LINK_LIBRARIES OpenSSL::Crypto)
    target_include_directories(OpenSSL::SSL INTERFACE
      ${OPENSSL_BIN_DIR}/include ${OPENSSL_SRC_DIR}/include)
    set(OpenSSL_FOUND TRUE)
    set(OPENSSL_VERSION "3.5.10")
    set(CMAKE_DISABLE_FIND_PACKAGE_OpenSSL TRUE)
    message(STATUS "OpenSSL: fetching 3.5.10, ExternalProject mingw64 (static)")
  endif()

  # --- libtorrent-rasterbar 2.0.16 (latest 2.0.x; 2.1.x exists) -----------
  FetchContent_Declare(
    libtorrent
    URL https://github.com/arvidn/libtorrent/releases/download/v2.0.16/libtorrent-rasterbar-2.0.16.tar.gz
    URL_HASH SHA256=8463b8d786141c3923dbf54ab34e5c3312af9913b591239cb0e30f66ead34b9b
  )
  set(build_tests OFF CACHE BOOL "" FORCE)
  set(build_examples OFF CACHE BOOL "" FORCE)
  set(build_tools OFF CACHE BOOL "" FORCE)
  set(python-bindings OFF CACHE BOOL "" FORCE)
  set(python-egg-info OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(libtorrent)

  if(TARGET openssl-ep)
    add_dependencies(torrent-rasterbar openssl-ep)
  endif()

  add_executable(lt_probe src/lt_probe.cpp)
  target_link_libraries(lt_probe PRIVATE torrent-rasterbar)

  add_library(engine src/engine.cpp src/settings_map.cpp)
  target_include_directories(engine PUBLIC src)
  target_link_libraries(engine PUBLIC torrent-rasterbar settings)

  target_link_libraries(transmission-lt PRIVATE engine)

  add_executable(engine_test tests/engine_test.cpp)
  target_link_libraries(engine_test PRIVATE engine)
  add_test(NAME engine_test COMMAND engine_test)

  add_library(rpc src/http_server.cpp src/rpc_fields.cpp src/torrent_store.cpp src/rpc_server.cpp)
  target_include_directories(rpc PUBLIC src)
  target_link_libraries(rpc PUBLIC engine settings)
  if(WIN32)
    target_link_libraries(rpc PUBLIC ws2_32)
  endif()

  target_link_libraries(transmission-lt PRIVATE rpc)

  add_executable(http_server_test tests/http_server_test.cpp)
  target_link_libraries(http_server_test PRIVATE rpc)
  add_test(NAME http_server_test COMMAND http_server_test)

  add_executable(rpc_server_test tests/rpc_server_test.cpp)
  target_link_libraries(rpc_server_test PRIVATE rpc)
  add_test(NAME rpc_server_test COMMAND rpc_server_test)

  install(TARGETS transmission-lt RUNTIME DESTINATION bin)
endif()
