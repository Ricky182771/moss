cmake_minimum_required(VERSION 3.16)
project(texto LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(texto src/texto.cpp)
target_include_directories(texto PUBLIC include)
target_compile_options(texto PRIVATE -Wall -Wextra)

enable_testing()
add_executable(test_texto tests/test_texto.cpp)
target_link_libraries(test_texto PRIVATE texto)
add_test(NAME test_texto COMMAND test_texto)
