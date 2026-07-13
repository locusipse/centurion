# ------------------------------------------------------------------------------
# centurion::service — transport-independent Protobuf application services.
# ------------------------------------------------------------------------------
add_library(centurion_service STATIC)
add_library(centurion::service ALIAS centurion_service)

# Generated Protobuf parsing headers do not compile in a Clang module interface
# with the pinned toolchain. Keep this generated-type boundary as the narrow
# header exception documented by the project style guide.
target_sources(
  centurion_service
  PUBLIC FILE_SET
         HEADERS
         BASE_DIRS
         "${CMAKE_CURRENT_SOURCE_DIR}"
         FILES
         run_service.hpp
         tcp_listener.hpp)
target_sources(centurion_service PRIVATE run_service.cpp tcp_listener.cpp)

target_link_libraries(
  centurion_service
  PUBLIC centurion_protocol_generated
  PRIVATE centurion::options centurion::warnings centurion::store centurion::notify centurion::async uv_a)
