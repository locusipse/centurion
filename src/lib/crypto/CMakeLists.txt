# ------------------------------------------------------------------------------
# centurion::crypto — the single home for cryptographic primitives: SHA-256/384,
# base64, constant-time comparison, CSPRNG tokens, and UUIDv7 generation.
# Wraps vendored Botan (minimized amalgamation) and uuidv7-h; no other target
# may use those directly (ADR-0024).
# ------------------------------------------------------------------------------
add_library(centurion_crypto STATIC)
add_library(centurion::crypto ALIAS centurion_crypto)

target_sources(centurion_crypto PUBLIC FILE_SET CXX_MODULES FILES crypto.cppm)
target_sources(centurion_crypto PRIVATE crypto.cpp)

set_target_properties(centurion_crypto PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_crypto
  PRIVATE centurion::options centurion::warnings Botan::Botan Uuidv7::Uuidv7)
