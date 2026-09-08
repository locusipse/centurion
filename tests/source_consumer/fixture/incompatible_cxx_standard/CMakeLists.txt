cmake_minimum_required(VERSION 4.3)

project(centurion_source_consumer_incompatible_standard LANGUAGES CXX)

# A source consumer makes its language selection before adding Centurion.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_subdirectory("${CENTURION_SOURCE_DIR}" centurion)
