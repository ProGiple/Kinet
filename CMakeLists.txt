cmake_minimum_required(VERSION 3.20)
project(kinet VERSION 0.6.3 LANGUAGES CXX)

find_package(Threads REQUIRED)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(kinet-core INTERFACE)
target_sources(kinet-core INTERFACE
        ${CMAKE_CURRENT_SOURCE_DIR}/libs/kinet-core/include/kinet/core/Span.h
        ${CMAKE_CURRENT_SOURCE_DIR}/libs/kinet-core/include/kinet/core/Diagnostics.hpp
        ${CMAKE_CURRENT_SOURCE_DIR}/libs/kinet-core/include/kinet/core/PropsConfig.hpp
        ${CMAKE_CURRENT_SOURCE_DIR}/libs/kinet-core/include/kinet/core/StdlibLoader.hpp
)
target_include_directories(kinet-core INTERFACE
        ${CMAKE_CURRENT_SOURCE_DIR}/libs/kinet-core/include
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
        libs/kinet-vm/src/Vm.cpp
)
target_include_directories(kinet-vm PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/libs/kinet-vm/include
)
target_link_libraries(kinet-vm PUBLIC kinet-ir Threads::Threads)

add_executable(kn apps/kinet-cli/src/main.cpp)
target_link_libraries(kn PRIVATE kinet-vm)
target_compile_definitions(kn PRIVATE KINET_STDLIB_DIR="${CMAKE_CURRENT_SOURCE_DIR}/stdlib")

enable_testing()
add_executable(kn_tests tests/main.cpp)
target_link_libraries(kn_tests PRIVATE kinet-vm)
target_compile_definitions(kn_tests PRIVATE KINET_STDLIB_DIR="${CMAKE_CURRENT_SOURCE_DIR}/stdlib")
add_test(NAME kinet_suite COMMAND kn_tests)

if (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(kinet-frontend PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(kinet-sema PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(kinet-ir PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(kinet-vm PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(kn PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(kn_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()
