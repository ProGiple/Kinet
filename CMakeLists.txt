cmake_minimum_required(VERSION 3.20)
project(kinet VERSION 1.7.1 LANGUAGES CXX)

find_package(Threads REQUIRED)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(kinet-core INTERFACE)
target_sources(kinet-core INTERFACE
        ${CMAKE_CURRENT_SOURCE_DIR}/libs/kinet-core/include/kinet/core/Span.h
        ${CMAKE_CURRENT_SOURCE_DIR}/libs/kinet-core/include/kinet/core/Diagnostics.hpp
        ${CMAKE_CURRENT_SOURCE_DIR}/libs/kinet-core/include/kinet/core/Target.hpp
        ${CMAKE_CURRENT_SOURCE_DIR}/libs/kinet-core/include/kinet/core/Platform.hpp
        ${CMAKE_CURRENT_SOURCE_DIR}/libs/kinet-core/include/kinet/core/PropsConfig.hpp
        ${CMAKE_CURRENT_SOURCE_DIR}/libs/kinet-core/include/kinet/core/PackageFetcher.hpp
        ${CMAKE_CURRENT_SOURCE_DIR}/libs/kinet-core/include/kinet/core/ProjectTemplate.hpp
        ${CMAKE_CURRENT_SOURCE_DIR}/libs/kinet-core/include/kinet/core/StdlibLoader.hpp
)
target_include_directories(kinet-core INTERFACE
        ${CMAKE_CURRENT_SOURCE_DIR}/libs/kinet-core/include
)
target_compile_definitions(kinet-core INTERFACE
        KINET_VERSION="${PROJECT_VERSION}"
)

add_library(kinet-frontend STATIC
        libs/kinet-frontend/include/kinet/frontend/Token.hpp
        libs/kinet-frontend/include/kinet/frontend/Lexer.hpp
        libs/kinet-frontend/include/kinet/frontend/Ast.hpp
        libs/kinet-frontend/include/kinet/frontend/AstCloner.hpp
        libs/kinet-frontend/include/kinet/frontend/Parser.hpp
        libs/kinet-frontend/include/kinet/frontend/CHeaderParser.hpp
        libs/kinet-frontend/include/kinet/frontend/CppBridgeGen.hpp
        libs/kinet-frontend/src/Lexer.cpp
        libs/kinet-frontend/src/Parser.cpp
)
target_include_directories(kinet-frontend PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/libs/kinet-frontend/include
)
target_link_libraries(kinet-frontend PUBLIC kinet-core)

add_library(kinet-sema STATIC
        libs/kinet-sema/include/kinet/sema/Types.hpp
        libs/kinet-sema/include/kinet/sema/Marks.hpp
        libs/kinet-sema/include/kinet/sema/SemaContext.hpp
        libs/kinet-sema/include/kinet/sema/TypeChecker.hpp
        libs/kinet-sema/src/TypeChecker.cpp
)
target_include_directories(kinet-sema PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/libs/kinet-sema/include
)
target_link_libraries(kinet-sema PUBLIC kinet-frontend)

add_library(kinet-ir STATIC
        libs/kinet-ir/include/kinet/ir/Bytecode.hpp
        libs/kinet-ir/include/kinet/ir/Compiler.hpp
        libs/kinet-ir/include/kinet/ir/Optimizer.hpp
        libs/kinet-ir/include/kinet/ir/Serializer.hpp
        libs/kinet-ir/src/Compiler.cpp
)
target_include_directories(kinet-ir PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/libs/kinet-ir/include
)
target_link_libraries(kinet-ir PUBLIC kinet-sema)

add_library(kinet-vm STATIC
        libs/kinet-vm/include/kinet/vm/StringFrame.hpp
        libs/kinet-vm/include/kinet/vm/Heap.hpp
        libs/kinet-vm/include/kinet/vm/Vm.hpp
        libs/kinet-vm/include/kinet/vm/MarkProcessorBridge.hpp
        libs/kinet-vm/include/kinet/vm/SqliteEngine.hpp
        libs/kinet-vm/include/kinet/vm/MysqlEngine.hpp
        libs/kinet-vm/include/kinet/vm/PostgresEngine.hpp
        libs/kinet-vm/include/kinet/vm/CryptoEngine.hpp
        libs/kinet-vm/src/Vm.cpp
)
target_include_directories(kinet-vm PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/libs/kinet-vm/include
)
if (WIN32)
    target_link_libraries(kinet-vm PUBLIC kinet-ir Threads::Threads ws2_32)
elseif (ANDROID)
    target_link_libraries(kinet-vm PUBLIC kinet-ir Threads::Threads ${CMAKE_DL_LIBS} log)
else()
    target_link_libraries(kinet-vm PUBLIC kinet-ir Threads::Threads ${CMAKE_DL_LIBS})
endif()

find_package(OpenSSL QUIET)
if (OpenSSL_FOUND)
    target_link_libraries(kinet-vm PUBLIC OpenSSL::Crypto)
    target_compile_definitions(kinet-vm PUBLIC KINET_HAVE_OPENSSL=1)
endif()

find_package(PkgConfig QUIET)
if (PkgConfig_FOUND)
    pkg_check_modules(SODIUM QUIET IMPORTED_TARGET libsodium)
    if (SODIUM_FOUND)
        target_link_libraries(kinet-vm PUBLIC PkgConfig::SODIUM)
        target_compile_definitions(kinet-vm PUBLIC KINET_HAVE_LIBSODIUM=1)
    endif()
    pkg_check_modules(LIBCRYPT QUIET IMPORTED_TARGET libxcrypt)
    if (LIBCRYPT_FOUND)
        target_link_libraries(kinet-vm PUBLIC PkgConfig::LIBCRYPT)
        target_compile_definitions(kinet-vm PUBLIC KINET_HAVE_LIBCRYPT=1)
    endif()
endif()
if (NOT LIBCRYPT_FOUND AND NOT WIN32)
    find_library(LIBCRYPT_LIB crypt)
    if (LIBCRYPT_LIB)
        target_link_libraries(kinet-vm PUBLIC ${LIBCRYPT_LIB})
        target_compile_definitions(kinet-vm PUBLIC KINET_HAVE_LIBCRYPT=1)
    endif()
endif()

add_library(kinet-rt STATIC
        libs/kinet-rt/include/kinet/rt/KinetRt.h
        libs/kinet-rt/src/KinetRt.cpp
)
target_include_directories(kinet-rt PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/libs/kinet-rt/include
)
target_link_libraries(kinet-rt PUBLIC kinet-vm)

add_library(kinet-backend STATIC
        libs/kinet-backend/include/kinet/backend/JitEngine.hpp
        libs/kinet-backend/include/kinet/backend/LlvmAotEmitter.hpp
        libs/kinet-backend/include/kinet/backend/CrossToolchain.hpp
        libs/kinet-backend/src/JitEngine.cpp
        libs/kinet-backend/src/LlvmAotEmitter.cpp
        libs/kinet-backend/src/CrossToolchain.cpp
)
target_include_directories(kinet-backend PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/libs/kinet-backend/include
)
target_link_libraries(kinet-backend PUBLIC kinet-rt)
target_compile_definitions(kinet-backend PRIVATE
        KINET_RT_LIB_PATH="$<TARGET_FILE:kinet-rt>"
        KINET_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
)

option(KINET_BUILD_CLI "Build the kn CLI executable" ON)
option(KINET_BUILD_TESTS "Build the kn_tests test suite" ON)

if (KINET_BUILD_CLI)
    add_executable(kn apps/kinet-cli/src/main.cpp)
    target_link_libraries(kn PRIVATE kinet-backend)
    target_compile_definitions(kn PRIVATE KINET_STDLIB_DIR="${CMAKE_CURRENT_SOURCE_DIR}/stdlib")
endif()

if (KINET_BUILD_TESTS)
    enable_testing()
    add_executable(kn_tests tests/main.cpp)
    target_link_libraries(kn_tests PRIVATE kinet-backend)
    target_compile_definitions(kn_tests PRIVATE KINET_STDLIB_DIR="${CMAKE_CURRENT_SOURCE_DIR}/stdlib")
    add_test(NAME kinet_suite COMMAND kn_tests)
endif()

if (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(kinet-frontend PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(kinet-sema PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(kinet-ir PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(kinet-vm PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(kinet-rt PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(kinet-backend PRIVATE -Wall -Wextra -Wpedantic)
    if (KINET_BUILD_CLI)
        target_compile_options(kn PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if (KINET_BUILD_TESTS)
        target_compile_options(kn_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

include(GNUInstallDirs)
install(TARGETS kn RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY stdlib/ DESTINATION ${CMAKE_INSTALL_DATADIR}/kinet/stdlib)
