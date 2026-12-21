# The base every Centurion capability stands on: the admission each one declares, the check of a grant's limits, the
# refusal helper, the lazily started worker pool, and the registration of each capability's start-time grant check.
# A library with no policy of its own: what a capability does is its own.
centurion_add_module(capability
  LAYER lib
  INTERFACES capability.cppm
  SOURCES capability.cpp
  DEPS
    centurion_engine::async
    centurion_engine::capability
    centurion_engine::json
    centurion_engine::runtime
    centurion_engine::store)
